// G1's stages: each a step function over its State (see g1.h).
#include "g1.h"

koibl_status g1_step_src(void *sv, koibl_io *io) {
    g1_src *s = sv;
    while (koibl_room(io, 0) && s->next < s->end) koibl_emit(io, 0, s->next++);
    return s->next == s->end ? KOIBL_DONE : KOIBL_CONTINUE;
}

// Variable output with a cursor in State: a big expansion is many steps.
koibl_status g1_step_exp(void *sv, koibl_io *io) {
    g1_exp *s = sv;
    while (koibl_room(io, 0)) {
        if (!s->has) {
            if (s->pidx == s->npend) {
                s->npend = koibl_pop(io, 0, s->pend, 16);
                s->pidx = 0;
                if (!s->npend) break;
            }
            s->id = s->pend[s->pidx++];
            s->m = g1_m(s->id);
            s->j = 0;
            s->has = 1;
        }
        while (s->j < s->m && koibl_room(io, 0)) koibl_emit(io, 0, (s->id << 3) | s->j++);
        if (s->j == s->m) s->has = 0;
    }
    io->pending = s->has || s->pidx < s->npend;
    return io->final && !io->pending ? KOIBL_DONE : KOIBL_CONTINUE;
}

koibl_status g1_step_bin(void *sv, koibl_io *io) {
    (void)sv;
    int buf[G1_BIN_POP];
    int n = koibl_pop(io, 0, buf, G1_BIN_POP);
    for (int j = 0; j < n; j++) koibl_emit(io, g1_key(buf[j]), buf[j]);
    return io->final ? KOIBL_DONE : KOIBL_CONTINUE;
}

koibl_status g1_step_acc(void *sv, koibl_io *io) {
    g1_acc *s = sv;
    int buf[16];
    int n = koibl_pop(io, 0, buf, 16);
    for (int j = 0; j < n; j++) s->sums[g1_bucket(buf[j])] += buf[j];
    s->count += n;
    return io->final ? KOIBL_DONE : KOIBL_CONTINUE;
}
