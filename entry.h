#ifndef INSTAR_ENTRY_H
#define INSTAR_ENTRY_H
#include "value.h"
#include <string.h>
// Only this file calls a program's functions, so the C compiler may build one into its caller or
// leave it out. A server in C that starts some by name, like compat/, defines LM_PRIVATE as empty.
#ifndef LM_PRIVATE
#define LM_PRIVATE static
#endif
#pragma GCC diagnostic ignored "-Wunused-function"
// A function with many slots stays one, so that its frame is not added to its caller's.
#define LM_APART __attribute__((noinline))
// GCC needs a hint to fully unroll short loops once the compiler has prepaid their work.
#if defined(__GNUC__) && !defined(__clang__) && defined(__OPTIMIZE__)
#define LM_UNROLL_SMALL _Pragma("GCC unroll 16")
#else
#define LM_UNROLL_SMALL
#endif
#ifndef INSTAR_TOOL
#include "runtime/rt.h"
// A function makes sure 64 KiB of stack are left once its own frame is on it. So a frame has to
// fit in what its caller left, or it could run past the guard page. The driver enables this
// diagnostic at 48 KiB with -Wframe-larger-than=49152.
#ifdef __clang__
#pragma clang diagnostic error "-Wframe-larger-than"
#else
#pragma GCC diagnostic error "-Wframe-larger-than=49152"
#endif
// A single state frame survives tail transitions between any two actors.
typedef struct State State;
typedef void (*Step)(State *, V *);
struct State {
    Step next;
    LmFrame roots;
    V args[128];
};
static inline void transition(State *st, Step next, int n, V *a) {
    st->next = next;
    st->roots.count = n;
    if (n)
        memcpy(st->args, a, n * sizeof(V));
}
static inline V launch(Step step, int n, V *a) {
    State st;
    transition(&st, step, n, a);
    st.roots.prev = lm_top;
    st.roots.slots = st.args;
    lm_top = &st.roots;
    rt_args_taken(a);
    while (st.next) {
        Step run = st.next;
        st.next = NULL;
        int tmark = lm_turn_begin(&st.roots);
        run(&st, st.args);
        lm_turn_end(&st.roots, tmark);
    }
    return lm_return(&st.roots, VUNIT);
}
#endif
#endif
