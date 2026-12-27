
#ifndef BSG_ZYNQ_PL_H
#define BSG_ZYNQ_PL_H

// KV260 (Ubuntu, no PYNQ) implementation of the bsg_zynq_pl host API.
//
// Replaces zynq-parrot/cosim/include/zynq/bsg_zynq_pl.h, which uses
// pybind11 + pynq for two things:
//   - loading the bitstream (pynq.Overlay): here the design is loaded
//     beforehand with `xmutil loadapp`, so the constructor only checks that
//     the PL answers;
//   - allocate_dram (pynq.allocate): here a physically contiguous buffer
//     comes from the u-dma-buf driver (github.com/ikwzm/udmabuf), loaded as
//     `insmod u-dma-buf.ko udmabuf0=<bytes>`. The buffer is mapped with
//     O_SYNC, so the CPU mapping is uncached and coherent with the PL, which
//     matches what upstream gets from pynq.allocate.
//
// Register access (mmap of /dev/mem at GP0/GP1) is unchanged and comes from
// bsg_zynq_pl_hardware.h.

#if !defined(__arm__) && !defined(__aarch64__)
#error this file intended only to be compiled on an ARM (Zynq) platform
#endif

#include "bsg_argparse.h"
#include "bsg_printing.h"
#include "zynq_headers.h"
#include <assert.h>
#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <map>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

#include "bsg_zynq_pl_hardware.h"

#ifndef UDMABUF_NAME
#define UDMABUF_NAME "udmabuf0"
#endif

class bsg_zynq_pl : public bsg_zynq_pl_hardware {
  private:
    struct dram_buf {
        int fd;
        size_t len;
    };
    std::map<void *, dram_buf> dram_map;
    bool udmabuf_used = false;

    // u-dma-buf prints "size" in decimal and "phys_addr" as 0x-prefixed
    // hex; base 0 parses both.
    static unsigned long read_sysfs_ulong(const char *attr) {
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/%s",
                 UDMABUF_NAME, attr);
        FILE *f = fopen(path, "r");
        if (!f) {
            bsg_pr_err("bsg_zynq_pl: cannot open %s (%s); is u-dma-buf "
                       "loaded?\n",
                       path, strerror(errno));
            exit(2);
        }
        char buf[64] = {0};
        char *ok = fgets(buf, sizeof(buf), f);
        fclose(f);
        assert(ok);
        return strtoul(buf, NULL, 0);
    }

  public:
    bsg_zynq_pl(int argc, char *argv[]) {
        printf("// bsg_zynq_pl (kv260): be sure to run as root, with the "
               "design loaded by xmutil\n");
        init();
    }

    ~bsg_zynq_pl(void) {
        for (auto &kv : dram_map) {
            munmap(kv.first, kv.second.len);
            close(kv.second.fd);
        }
        deinit();
    }

    void tick(void) override { /* Does nothing on PS */ }

    void start(void) override { printf("bsg_zynq_pl: start() called\n"); }

    void stop(void) override { printf("bsg_zynq_pl: stop() called\n"); }

    int done(void) override {
        printf("bsg_zynq_pl: done() called, exiting\n");
        return (status > 0);
    }

    // returns virtual pointer, writes physical address into physical_ptr
    void *allocate_dram(unsigned long len_in_bytes,
                        unsigned long *physical_ptr) override {
        // u-dma-buf gives one buffer per device node; one allocation is all
        // the hammerblade-example host program makes.
        assert(!udmabuf_used);

        unsigned long size = read_sysfs_ulong("size");
        if (size < len_in_bytes) {
            bsg_pr_err("bsg_zynq_pl: %s holds %lu bytes, %lu requested\n",
                       UDMABUF_NAME, size, len_in_bytes);
            exit(2);
        }
        unsigned long phys = read_sysfs_ulong("phys_addr");

        char dev[64];
        snprintf(dev, sizeof(dev), "/dev/%s", UDMABUF_NAME);
        int fd = open(dev, O_RDWR | O_SYNC);
        if (fd < 0) {
            bsg_pr_err("bsg_zynq_pl: open %s: %s\n", dev, strerror(errno));
            exit(2);
        }
        void *va = mmap(NULL, len_in_bytes, PROT_READ | PROT_WRITE,
                        MAP_SHARED, fd, 0);
        if (va == MAP_FAILED) {
            bsg_pr_err("bsg_zynq_pl: mmap %s: %s\n", dev, strerror(errno));
            exit(2);
        }
        // Clear the buffer: the PL must not see a previous run's data.
        // Not memset: the O_SYNC mapping is non-cacheable, and aarch64
        // glibc's memset uses DC ZVA, which raises SIGBUS on such memory
        // (measured: Bus error on the KV260). Plain aligned stores are fine.
        volatile uint64_t *w = (volatile uint64_t *)va;
        for (size_t i = 0; i < len_in_bytes / sizeof(uint64_t); i++)
            w[i] = 0;

        dram_map[va] = {fd, (size_t)len_in_bytes};
        udmabuf_used = true;
        *physical_ptr = phys;
        printf("bsg_zynq_pl: allocate_dram %lu bytes from %s: va=%p "
               "pa=0x%lx\n",
               len_in_bytes, dev, va, phys);
        return va;
    }

    void free_dram(void *virtual_ptr) override {
        auto it = dram_map.find(virtual_ptr);
        if (it == dram_map.end()) {
            printf("bsg_zynq_pl: free_dram() called on unknown ptr=%p\n",
                   virtual_ptr);
            return;
        }
        munmap(it->first, it->second.len);
        close(it->second.fd);
        dram_map.erase(it);
        udmabuf_used = false;
    }

    int32_t shell_read(uintptr_t addr) override { return axil_read(addr); }

    void shell_write(uintptr_t addr, int32_t data, uint8_t wmask) override {
        axil_write(addr, data, wmask);
    }
};

#endif
