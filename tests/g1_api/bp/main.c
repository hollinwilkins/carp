// G1 through the carp API, BlackParrot side, written by hand (M2 P1).
//
// Builds G1 (milestone1.md 4.5) with carp_graph_new/carp_stage_new/..., runs
// the 8 phases of tests/g1 (streaming and bulk, 1-4 workers) and checks the
// accumulators against a reference computed here.
#include <string.h>
#include "carp.h"
#include "carp_bp.h"
#include "g1.h"

#define N_IDS 4096

// P1 has no plugin: stand-ins name the stages, in the tiles' carp__kinds order.
static void k_src(void) {}
static void k_exp(void) {}
static void k_bin(void) {}
static void k_acc(void) {}
const carp_kind_info carp__host_kinds[] = {
    { k_src, "g1_step_src", sizeof(g1_src) },
    { k_exp, "g1_step_exp", sizeof(g1_exp) },
    { k_bin, "g1_step_bin", 0 },
    { k_acc, "g1_step_acc", sizeof(g1_acc) },
};
const int carp__n_kinds = 4;

static g1_acc expect[G1_SINKS];

int main(int argc, char **argv) {
    int total = 0, bad = 0;
    memset(expect, 0, sizeof expect);
    for (int i = 0; i < N_IDS; i++)
        for (int j = 0; j < g1_m(i); j++) {
            int v = (i << 3) | j, k = g1_key(v);
            expect[k].sums[g1_bucket(v)] += v;
            expect[k].count++;
            total++;
        }
    for (int ph = 0; ph < 8; ph++) {
        int bulk = ph >= 4, w = ph % 4 + 1;
        carp_graph *g = carp_graph_new();
        carp_queue *q_src = carp_queue_new(g, bulk ? 4096 : 64);
        carp_queue *q_exp = carp_queue_new(g, bulk ? 32768 : 128);
        carp_queue *q_bin[G1_SINKS];
        for (int k = 0; k < G1_SINKS; k++) q_bin[k] = carp_queue_new(g, bulk ? 32768 : 64);
        carp_stage *src = carp_stage_new(g, k_src, &(g1_src){ 0, N_IDS }, sizeof(g1_src));
        carp_output(src, q_src, 16);
        for (int e = 0; e < 2; e++) {
            carp_stage *ex = carp_stage_new(g, k_exp, &(g1_exp){ .npend = 0 }, sizeof(g1_exp));
            carp_input(ex, q_src);
            carp_output(ex, q_exp, 16);
            carp_batch(ex, 4);
        }
        for (int b = 0; b < 2; b++) {
            carp_stage *bin = carp_stage_new(g, k_bin, NULL, 0);
            carp_input(bin, q_exp);
            for (int k = 0; k < G1_SINKS; k++) carp_output(bin, q_bin[k], G1_BIN_POP);
            carp_batch(bin, G1_BIN_POP);
        }
        carp_stage *acc[G1_SINKS];
        for (int k = 0; k < G1_SINKS; k++) {
            acc[k] = carp_stage_new(g, k_acc, &(g1_acc){ 0 }, sizeof(g1_acc));
            carp_input(acc[k], q_bin[k]);
            carp_batch(acc[k], 16);
        }
        carp_run_stats st = carp_run(g, (carp_run_opts){ .workers = w, .bulk = bulk });
        int errors = st.error ? 1000 : 0;
        for (int k = 0; k < G1_SINKS; k++) {
            g1_acc a;
            carp_state_read(acc[k], &a, sizeof a);
            if (memcmp(&a, &expect[k], sizeof a)) errors++;
        }
        bad += errors;
        carp_bp_puts(bulk ? "bulk  " : "stream");
        carp_bp_puts(" w="); carp_bp_putu(w);
        carp_bp_puts(" cycles/item="); carp_bp_putfix(st.cycles, total);
        carp_bp_puts(" steps="); carp_bp_putu(st.steps);
        carp_bp_puts(" errors="); carp_bp_putu(errors);
        carp_bp_puts(" hwm="); carp_bp_putu(carp_queue_hwm(q_src)); bp_cprint(',');
        carp_bp_putu(carp_queue_hwm(q_exp)); bp_cprint(',');
        carp_bp_putu(carp_queue_hwm(q_bin[0])); bp_cprint('\n');
    }
    carp_stop();
    carp_bp_puts(bad ? "g1_api: FAIL\n" : "g1_api: PASS\n");
    bp_finish(bad ? 1 : 0);
}
