/* Host test of vtest/gpud_query_retry.h: how long an owner waits before it polls its query-gated fences again.
 * cc -std=gnu11 -Wall -Wextra -Werror -Igpu-server/vtest -o build/query-retry gpu-server/tests/query-retry.c && build/query-retry
 *
 * The rule the Half-Life 2 / KWin session needed: a poll that could not run because another connection held the renderer lock is
 * retried in a millisecond, never in 20 ms (KWin's composite fence was ready after ~1 ms and retired 20 ms later), and a poll that ran
 * and found a query without a result backs off from 1 ms to the old 20 ms, not the other way round. */
#include "gpud_query_retry.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    /* 1. the renderer lock was not free: 1 ms, however many times in a row it was not (a game submits every frame) */
    for (unsigned failures = 0; failures < 100000; failures++)
        assert(gpud_query_retry_ms(failures, true) == 1u);

    /* 2. a query without a result: 1, 1, 2, 2, 4, 4, 8, 8, 16, 16, then the longest wait */
    static const unsigned expect[] = {1, 1, 2, 2, 4, 4, 8, 8, 16, 16, 20, 20, 20};
    for (unsigned i = 0; i < sizeof(expect) / sizeof(expect[0]); i++)
        assert(gpud_query_retry_ms(i + 1u, false) == expect[i]);
    assert(gpud_query_retry_ms(0, false) == 1u);               /* a caller that forgot to count still gets the short wait */
    assert(gpud_query_retry_ms(1000000, false) == GPUD_QUERY_RETRY_MAX_MS);
    assert(gpud_query_retry_ms(~0u, false) == GPUD_QUERY_RETRY_MAX_MS);

    /* 3. never more than the longest wait, never less than a millisecond (a zero would spin the owner's poll loop) */
    for (unsigned failures = 0; failures < 1000; failures++) {
        for (int busy = 0; busy < 2; busy++) {
            const uint32_t ms = gpud_query_retry_ms(failures, busy);
            assert(ms >= 1u && ms <= GPUD_QUERY_RETRY_MAX_MS);
        }
    }

    /* 4. what the old fixed wait cost a composite: it needed one lock-busy poll, then 20 ms; now 1 ms (a handful of
     * polls inside a 5 ms submit retire the fence within a millisecond of the holder letting go) */
    unsigned waited_ms = 0, polls = 0;
    for (unsigned submit_left_ms = 5; submit_left_ms; polls++) {   /* the holder is inside a 5 ms submit when the owner first polls */
        const unsigned step = gpud_query_retry_ms(polls + 1u, true);
        waited_ms += step;
        submit_left_ms = submit_left_ms > step ? submit_left_ms - step : 0;
    }
    assert(waited_ms == 5u && polls == 5u);
    assert(waited_ms < 20u);

    puts("PASS query-retry");
    return 0;
}
