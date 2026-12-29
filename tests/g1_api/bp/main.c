// G1 through the koibl API, BlackParrot side, written by hand (M2 P1).
//
// Builds G1 (milestone1.md 4.5) with koibl_graph_new/koibl_stage_new/..., runs
// the 8 phases of tests/g1 (streaming and bulk, 1-4 workers) and checks the
// accumulators against a reference computed here.
#include <string.h>
#include "koibl.h"
#include "g1.h"

#define N_IDS 4096

// P1 has no plugin: stand-ins name the stages, in the tiles' koibl__kinds order.
static void k_src(void) {}
static void k_exp(void) {}
static void k_bin(void) {}
static void k_acc(void) {}
const koibl_kind_info koibl__host_kinds[] = {
    { k_src, "g1_step_src", sizeof(g1_src) },
    { k_exp, "g1_step_exp", sizeof(g1_exp) },
    { k_bin, "g1_step_bin", 0 },
    { k_acc, "g1_step_acc", sizeof(g1_acc) },
};
const int koibl__n_kinds = 4;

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
        koibl_graph *g = koibl_graph_new();
        koibl_queue *q_src = koibl_queue_new(g, bulk ? 4096 : 64);
        koibl_queue *q_exp = koibl_queue_new(g, bulk ? 32768 : 128);
        koibl_queue *q_bin[G1_SINKS];
        for (int k = 0; k < G1_SINKS; k++) q_bin[k] = koibl_queue_new(g, bulk ? 32768 : 64);
        koibl_stage *src = koibl_stage_new(g, k_src, &(g1_src){ 0, N_IDS }, sizeof(g1_src));
        koibl_produce(src, q_src, 16);
        for (int e = 0; e < 2; e++) {
            koibl_stage *ex = koibl_stage_new(g, k_exp, &(g1_exp){ .npend = 0 }, sizeof(g1_exp));
            koibl_consume(ex, q_src);
            koibl_produce(ex, q_exp, 16);
            koibl_batch(ex, 4);
        }
        for (int b = 0; b < 2; b++) {
            koibl_stage *bin = koibl_stage_new(g, k_bin, NULL, 0);
            koibl_consume(bin, q_exp);
            for (int k = 0; k < G1_SINKS; k++) koibl_produce(bin, q_bin[k], G1_BIN_POP);
            koibl_batch(bin, G1_BIN_POP);
        }
        koibl_stage *acc[G1_SINKS];
        for (int k = 0; k < G1_SINKS; k++) {
            acc[k] = koibl_stage_new(g, k_acc, &(g1_acc){ 0 }, sizeof(g1_acc));
            koibl_consume(acc[k], q_bin[k]);
            koibl_batch(acc[k], 16);
        }
        koibl_run_stats st = koibl_run(g, (koibl_run_opts){ .workers = w, .bulk = bulk });
        int errors = st.error ? 1000 : 0;
        for (int k = 0; k < G1_SINKS; k++) {
            g1_acc a;
            koibl_state_read(acc[k], &a, sizeof a);
            if (memcmp(&a, &expect[k], sizeof a)) errors++;
        }
        bad += errors;
        koibl_bp_puts(bulk ? "bulk  " : "stream");
        koibl_bp_puts(" w="); koibl_bp_putu(w);
        koibl_bp_puts(" cycles/item="); koibl_bp_putfix(st.cycles, total);
        koibl_bp_puts(" steps="); koibl_bp_putu(st.steps);
        koibl_bp_puts(" errors="); koibl_bp_putu(errors);
        koibl_bp_puts(" hwm="); koibl_bp_putu(koibl_queue_hwm(q_src)); bp_cprint(',');
        koibl_bp_putu(koibl_queue_hwm(q_exp)); bp_cprint(',');
        koibl_bp_putu(koibl_queue_hwm(q_bin[0])); bp_cprint('\n');
    }
    koibl_stop();
    koibl_bp_puts(bad ? "g1_api: FAIL\n" : "g1_api: PASS\n");
    bp_finish(bad ? 1 : 0);
}
