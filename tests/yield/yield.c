// carp_yield (docs/planning/milestone5.md P1): a stage whose work is one
// long loop with live integer and float state, run on a DRAM stack with
// carp_deep_call, suspended with carp_yield every time its window fills
// and resumed by the next step, possibly on another tile.
//
//   gen[G] -> q -> check
//
// gen i emits i*1000003 + 7*k for k = 0..N-1, a float sum it keeps in
// registers across the yields, and an end marker with that sum. check
// verifies every gen's sequence is in order and complete, and the sums.
#include "carp.h"

#define G 3
#define N 1000
#define WIN 13              // a window: yields every 13 items (odd, on purpose)
#define STACK_BYTES 4096u

typedef struct {
    uint32_t id, stack, k, w, done, yields;
    uint32_t sum_bits;      // the float sum, as bits
    int32_t win[WIN];
} gen_t;

typedef struct {
    uint32_t next[G], ended[G], bad, items;
    uint32_t sum_bits[G];
} check_t;

static void gen_loop(void *p) {
    gen_t *s = (gen_t *)p;
    float sum = 0.0f;               // lives across yields, in fs registers or the stack
    uint32_t base = s->id * 1000003u;
    for (uint32_t k = 0; k < N; k++) {
        sum += (float)(k & 255) * 0.5f;
        s->win[s->w++] = (int32_t)(base + 7u * k);
        if (s->w == WIN) {
            s->yields++;
            carp_yield();
        }
    }
    union { float f; uint32_t u; } c = { .f = sum };
    s->sum_bits = c.u;
}

__stage__ carp_status yield_gen(gen_t *s, carp_io *io) {
    if (!s->done) s->done = !carp_deep_call(gen_loop, s, s->stack, STACK_BYTES);
    // the window: up to WIN items, then (when done) the id and the sum
    for (uint32_t j = 0; j < s->w; j++) carp_emit(io, 0, s->win[j]);
    s->w = 0;
    if (!s->done) return CARP_CONTINUE;
    carp_emit(io, 0, -1);
    carp_emit(io, 0, (int32_t)s->id);
    carp_emit(io, 0, (int32_t)s->sum_bits);
    return CARP_DONE;
}

__stage__ carp_status yield_check(check_t *s, carp_io *io) {
    int v[3];
    while (carp_pop(io, 0, v, 1)) {
        if (v[0] == -1) {
            // an end marker comes in one commit with its id and sum
            if (carp_pop(io, 0, v + 1, 2) != 2 || (uint32_t)v[1] >= G) { s->bad++; continue; }
            s->ended[v[1]] = 1;
            s->sum_bits[v[1]] = (uint32_t)v[2];
            continue;
        }
        uint32_t i = (uint32_t)v[0] / 1000003u, k = ((uint32_t)v[0] - i * 1000003u) / 7u;
        if (i >= G || k != s->next[i]) s->bad++;
        else s->next[i]++;
        s->items++;
    }
    return io->final ? CARP_DONE : CARP_CONTINUE;
}

/* ------------------------------------------------------------ host */

int main(void) {
    float want = 0.0f;
    for (uint32_t k = 0; k < N; k++) want += (float)(k & 255) * 0.5f;
    union { float f; uint32_t u; } w = { .f = want };
    static const uint32_t zero[CARP_DEEP_CTX_BYTES / 4];
    int bad_runs = 0;
    for (int workers = 1; workers <= 4; workers++) {
        carp_graph *g = carp_graph_new();
        carp_queue *q = carp_queue_new(g, 64);
        carp_stage *gens[G];
        for (int i = 0; i < G; i++) {
            gen_t st = { .id = (uint32_t)i, .stack = carp_alloc(STACK_BYTES) };
            carp_write(st.stack, zero, sizeof zero);        // not suspended
            gens[i] = carp_stage_new(g, yield_gen, &st, sizeof st);
            carp_output(gens[i], q, WIN + 3);
        }
        carp_stage *chk = carp_stage_new(g, yield_check, &(check_t){ 0 }, sizeof(check_t));
        carp_input(chk, q);
        carp_run_stats rs = carp_run(g, (carp_run_opts){ .workers = workers });
        check_t c;
        carp_state_read(chk, &c, sizeof c);
        uint32_t errors = rs.error ? 1000u : 0u, yields = 0;
        errors += c.bad;
        for (int i = 0; i < G; i++) {
            gen_t st;
            carp_state_read(gens[i], &st, sizeof st);
            yields += st.yields;
            if (c.next[i] != N || !c.ended[i] || c.sum_bits[i] != w.u) errors++;
        }
        carp_print("yield w="); carp_print_u((uint64_t)workers);
        carp_print(" cycles="); carp_print_u(rs.cycles); carp_print(" steps="); carp_print_u(rs.steps);
        carp_print(" items="); carp_print_u(c.items); carp_print(" yields="); carp_print_u(yields);
        carp_print(" errors="); carp_print_u(errors); carp_print("\n");
        bad_runs += errors != 0;
    }
    // the same graph with the host running every step (carp.h, host deep calls)
    {
        carp_graph *g = carp_graph_new();
        carp_queue *q = carp_queue_new(g, 64);
        carp_stage *gens[G];
        for (int i = 0; i < G; i++) {
            gen_t st = { .id = (uint32_t)i, .stack = carp_alloc(STACK_BYTES) };
            gens[i] = carp_stage_new(g, yield_gen, &st, sizeof st);
            carp_output(gens[i], q, WIN + 3);
        }
        carp_stage *chk = carp_stage_new(g, yield_check, &(check_t){ 0 }, sizeof(check_t));
        carp_input(chk, q);
        carp_run_host(g);
        check_t c;
        carp_state_read(chk, &c, sizeof c);
        uint32_t errors = c.bad;
        for (int i = 0; i < G; i++)
            if (c.next[i] != N || !c.ended[i] || c.sum_bits[i] != w.u) errors++;
        carp_print("yield host items="); carp_print_u(c.items); carp_print(" errors="); carp_print_u(errors); carp_print("\n");
        bad_runs += errors != 0;
    }
    carp_print(bad_runs ? "yield: FAIL\n" : "yield: PASS\n");
    carp_exit(bad_runs);
}
