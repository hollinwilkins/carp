// One program, several backends (docs/planning/milestone12.md): the same
// graph run on the default api, then on each backend this build has, in one
// process. A backend it lacks reports "skipped".
//
//   gen[G] -> q -> sum
//
// gen i emits i*N + k for k = 0..N-1; sum checks the total and the count.
// One graph, built once, also runs on every backend in turn (M12-Q1).
#include "koibl.h"

#define G 4
#define N 2000

typedef struct { uint32_t id; } gen_t;
typedef struct { uint32_t items; uint64_t total; } sum_t;

__stage__ void be_gen(gen_t *s, koibl_io *io) {
    for (uint32_t k = 0; k < N; k++) koibl_emit(io, 0, (int)(s->id * N + k));
}

__stage__ void be_sum(sum_t *s, koibl_io *io) {
    int v[16], n;
    while ((n = koibl_pop(io, 0, v, 16)) > 0)
        for (int i = 0; i < n; i++) { s->items++; s->total += (uint32_t)v[i]; }
}

static koibl_graph *build(koibl_stage **sum) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 64);
    for (int i = 0; i < G; i++) {
        gen_t st = { .id = (uint32_t)i };
        koibl_produce(koibl_stage_new(g, be_gen, &st, sizeof st), q, 16);
    }
    *sum = koibl_stage_new(g, be_sum, &(sum_t){ 0 }, sizeof(sum_t));
    koibl_consume(*sum, q);
    return g;
}

// runs a graph on the current api (a new one if g is 0); 0 if it is right.
// Every run starts from the stages' initial states (M12-Q1).
static int run_once(const char *label, koibl_graph *g, koibl_stage *sum) {
    if (!g) g = build(&sum);
    koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ 0 });
    sum_t c;
    koibl_state_read(sum, &c, sizeof c);
    const uint64_t want = (uint64_t)G * N * (G * N - 1) / 2;
    const int bad = rs.error || c.items != G * N || c.total != want;
    koibl_print(label); koibl_print(" backend="); koibl_print(koibl_backend_name(koibl_get_backend()));
    koibl_print(" cycles="); koibl_print_u(rs.cycles);
    koibl_print(" items="); koibl_print_u(c.items);
    koibl_print(bad ? " FAIL\n" : " ok\n");
    return bad;
}

int main(void) {
    koibl_stage *reuse_sum;
    koibl_graph *reuse = build(&reuse_sum);     // one graph for every backend (M12-Q1)
    int bad = run_once("default", 0, 0);
    bad += run_once("reused", reuse, reuse_sum);
    const koibl_backend all[] = { koibl_backend_cpu, koibl_backend_hb, koibl_backend_bp };
    koibl_api *def = koibl_get_api();
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++) {
        if (all[i] == koibl_get_backend()) continue;     // the default run covered it
        koibl_options o = { .backend = all[i] };
        koibl_options_init(&o);
        koibl_api *api;
        if (koibl_api_init_alloc(&api, &o)) {
            koibl_print(koibl_backend_name(all[i])); koibl_print(": skipped\n");
            continue;
        }
        koibl_set_api(api);
        bad += run_once("explicit", 0, 0);
        bad += run_once("reused", reuse, reuse_sum);
        koibl_set_api(def);
        koibl_api_deinit(api);
    }
    koibl_print(bad ? "backends: FAIL\n" : "backends: PASS\n");
    koibl_exit(bad != 0);
}
