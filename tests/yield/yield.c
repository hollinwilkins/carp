// koibl_yield in a blocking stage (docs/planning/milestone6.md): a loop with
// live integer and float state, suspended with koibl_yield every WIN items
// and resumed by a later step, possibly on another tile.
//
//   gen[G] -> q -> check
//
// gen i emits i*1000003 + 7*k for k = 0..N-1, keeps a float sum in
// registers across the yields, and ends with a record: a marker, its id and
// that sum. check verifies every gen's sequence is in order and complete,
// and the sums. Gen 0 is yield_gen_deep, with 2 KB of locals: built with
// -DKOIBL_CORO_DMEM=1024 the others run in DMEM mode and it in DRAM mode.
#include "koibl.h"

#define G 3
#define N 1000
#define WIN 13              // yields every 13 items (odd, on purpose)
#define DEEP_WORDS 512      // yield_gen_deep's locals

typedef struct { uint32_t id, yields; } gen_t;

typedef struct {
    uint32_t next[G], ended[G], bad, items;
    uint32_t sum_bits[G];
} check_t;

static inline void gen_body(gen_t *s, koibl_io *io, volatile int32_t *hist) {
    float sum = 0.0f;               // lives across yields, in fs registers or the stack
    const uint32_t base = s->id * 1000003u;
    for (uint32_t k = 0; k < N; k++) {
        sum += (float)(k & 255) * 0.5f;
        const int32_t v = (int32_t)(base + 7u * k);
        if (hist) hist[k % DEEP_WORDS] = v;
        koibl_emit(io, 0, v);
        if (k % WIN == WIN - 1) {
            s->yields++;
            koibl_yield();
        }
    }
    if (hist && hist[(N - 1) % DEEP_WORDS] != (int32_t)(base + 7u * (N - 1))) sum = -1.0f;  // its stack survived
    union { float f; uint32_t u; } c = { .f = sum };
    koibl_emit_n(io, 0, (const int[]){ -1, (int)s->id, (int)c.u }, 3);
}

__stage__ void yield_gen(gen_t *s, koibl_io *io) { gen_body(s, io, 0); }

__stage__ void yield_gen_deep(gen_t *s, koibl_io *io) {
    volatile int32_t hist[DEEP_WORDS];
    gen_body(s, io, hist);
}

__stage__ void yield_check(check_t *s, koibl_io *io) {
    int v[3];
    while (koibl_pop(io, 0, v, 1)) {
        if (v[0] == -1) {
            // an end marker comes as a record with its id and sum
            if (koibl_pop_n(io, 0, v + 1, 2) != 2 || (uint32_t)v[1] >= G) { s->bad++; continue; }
            s->ended[v[1]] = 1;
            s->sum_bits[v[1]] = (uint32_t)v[2];
            continue;
        }
        uint32_t i = (uint32_t)v[0] / 1000003u, k = ((uint32_t)v[0] - i * 1000003u) / 7u;
        if (i >= G || k != s->next[i]) s->bad++;
        else s->next[i]++;
        s->items++;
    }
}

static koibl_graph *build(koibl_stage **gens, koibl_stage **chk) {
    koibl_graph *g = koibl_graph_new();
    koibl_queue *q = koibl_queue_new(g, 64);
    for (int i = 0; i < G; i++) {
        gen_t st = { .id = (uint32_t)i };
        gens[i] = i == 0 ? koibl_stage_new(g, yield_gen_deep, &st, sizeof st) : koibl_stage_new(g, yield_gen, &st, sizeof st);
        koibl_produce(gens[i], q, 16);
    }
    *chk = koibl_stage_new(g, yield_check, &(check_t){ 0 }, sizeof(check_t));
    koibl_consume(*chk, q);
    return g;
}

/* ------------------------------------------------------------ host */

int main(void) {
    float want = 0.0f;
    for (uint32_t k = 0; k < N; k++) want += (float)(k & 255) * 0.5f;
    union { float f; uint32_t u; } w = { .f = want };
    int bad_runs = 0;
    for (int workers = 1; workers <= 4; workers++) {
        koibl_stage *gens[G], *chk;
        koibl_graph *g = build(gens, &chk);
        koibl_run_stats rs = koibl_run(g, (koibl_run_opts){ .workers = workers });
        check_t c;
        koibl_state_read(chk, &c, sizeof c);
        uint32_t errors = rs.error ? 1000u : 0u, yields = 0;
        errors += c.bad;
        for (int i = 0; i < G; i++) {
            gen_t st;
            koibl_state_read(gens[i], &st, sizeof st);
            yields += st.yields;
            if (c.next[i] != N || !c.ended[i] || c.sum_bits[i] != w.u) errors++;
        }
        koibl_print("yield w="); koibl_print_u((uint64_t)workers);
        koibl_print(" cycles="); koibl_print_u(rs.cycles); koibl_print(" steps="); koibl_print_u(rs.steps);
        koibl_print(" items="); koibl_print_u(c.items); koibl_print(" yields="); koibl_print_u(yields);
        koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
        bad_runs += errors != 0;
    }
    // the same graph with the host running every step (koibl_run_host, host coroutines)
    {
        koibl_stage *gens[G], *chk;
        koibl_graph *g = build(gens, &chk);
        koibl_run_host(g);
        check_t c;
        koibl_state_read(chk, &c, sizeof c);
        uint32_t errors = c.bad;
        for (int i = 0; i < G; i++)
            if (c.next[i] != N || !c.ended[i] || c.sum_bits[i] != w.u) errors++;
        koibl_print("yield host items="); koibl_print_u(c.items); koibl_print(" errors="); koibl_print_u(errors); koibl_print("\n");
        bad_runs += errors != 0;
    }
    koibl_print(bad_runs ? "yield: FAIL\n" : "yield: PASS\n");
    koibl_exit(bad_runs);
}
