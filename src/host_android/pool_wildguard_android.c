/* pool_wildguard_android.c - containment for the pool free's wild block arg.
 *
 *   adb shell setprop debug.korra.wildguard 0     (kill switch; default ON)
 *
 * The queue-regime crash is the lifted pool free sub_00828D80(pool idx, block)
 * entered with block = 0x3F800000 (the float 1.0 - a clobbered pointer, not a
 * chunk). The body loads ebx = block at 0x828D84 and, after the pool's
 * EnterCriticalSection at 0x828D9F, calls sub_008297E0(block) which reads
 * [block-4], then sub_00829880(region, block, ...) whose coalesce writes
 * through the bogus header (0x7EFFFFF8) and faults. The block value cannot be
 * recovered from inside the allocator (it is already not a chunk), and a
 * recovery of the SIGSEGV is unsafe; the safe containment is at the argument.
 *
 * Hook: the free's own EnterCriticalSection shim in kernel32_android.c
 * (g_cur_func == 0x00828D80), AFTER the pool lock is held and BEFORE RETV(1).
 * The guest ebp is still the free's frame, so [ebp+8] is the pool index and
 * [ebp+0xC] the block. If the block is IMPLAUSIBLE this function logs it,
 * credits the pool's used-byte accounting, and returns 1; the shim then sets
 * g_ebx = 0. The lifted body (recomp_0054.c:91344-91365) still runs, with:
 *   - push 0 -> sub_008297E0(0) returns 0 directly (its NULL guard, no deref)
 *   - sub [pool_rec+0x40], (0 + 4): a 4-byte decrement (see accounting below)
 *   - push 0, push region -> sub_00829880(region, 0, 0) returns via its own
 *     NULL guard (0x829889 je 0x82990f) with NO writes
 *   - LeaveCriticalSection(pool+0x20), pops, return 1.
 * So no guest memory is written except the pool record's accounting word (and
 * the contention bookkeeping of the lock itself), and the lifted free's
 * calling convention is intact.
 *
 * Gates (cheap first, every MEM32 behind a committed-range test):
 *   a. block == 0 -> valid (the body's own normal NULL path).
 *   b. block not 4-aligned, or block-8 < KA_HEAP_BASE, or block+4 exceeds
 *      ka_heap_commit_end() -> implausible (64-bit arithmetic, no overflow).
 *   c. size = MEM32(block-4) & ~3; size < 12 or size > 0x10000000 ->
 *      implausible. Catches 0x3F800000 and 0x40000000 (both have [block-4]
 *      == 0 in the observed heap).
 *   d. cheap lower-bound membership: pool record = MEM32(0xCA1EF0) +
 *      idx*0x48; region = MEM32(rec+0x38) (the TLSF control block); the first
 *      chunk header is region+0xC70 (sub_00829800), so the first payload
 *      block is region+0xC78. A block below that cannot be a chunk of the
 *      claimed pool -> implausible. Only applied when the record and region
 *      are committed-range readable; otherwise skipped (never a false hit
 *      from a bad record).
 * Residual gap: a full region/chain walk is deliberately NOT done on every
 * free (it is O(chunks) and this path runs ~256 times/s). A wild block that
 * is in-heap, 4-aligned, at or above its pool's region start, and has a
 * plausible size header still passes; that shape is the poolwild/quarantine
 * instrument's job to report, not this containment's.
 *
 * Accounting (one-shot, no double-correct): the body subtracts size+4 from
 * [pool_rec+0x40] after the shim returns; with block nulled size=0 so the
 * decrement is 4 bytes. On a neutralised free this function adds +4 back to
 * [pool_rec+0x40] ONCE, before returning 1, under the same pool lock the body
 * holds. The body's later -4 nets to 0 and no correction is done at LeaveCS,
 * so a per-thread flag/state cannot be lost or double-applied. If the pool
 * record is not committed-range readable the credit is skipped (the body
 * would fault on the record anyway); no write is ever made outside the heap
 * range.
 *
 * What the original free call leaves behind: the block that the caller meant
 * to free (if there was a real one) is NOT freed - it stays allocated in the
 * pool (a leak of one block, not corruption) - and the pool's used-byte count
 * is unchanged thanks to the credit. The clobbered block value itself is
 * never dereferenced by the allocator.
 *
 * Interaction with pool_quarantine_android.c (not modified here):
 * ka_pool_q_free_entry runs pre-lock in the same EnterCS shim and caches the
 * ORIGINAL (pool, block) in its per-thread t_ctx. At LeaveCS
 * ka_pool_q_free_done re-reads the block's header (unchanged because the body
 * was nulled) and records it only if the header size is plausible AND the
 * next chunk still points back at this chunk; for the 0x3F800000 crash shape
 * [block-4] is 0, so free_done returns at its size check and nothing enters
 * the ring. With poolq off (default) t_ctx.active is never set and free_done
 * is a no-op besides the page watch. The read-only poolwild watch still logs
 * its [poolwild] line pre-lock; that is its purpose. The quarantine therefore
 * does not see the nulled free as a real free for the crash shape; in the
 * residual sane-header case it can only be dropped as merged/stale or, if
 * next->prev happens to equal the chunk, push a phantom record (instrument
 * only, default off).
 *
 * Cost: one pthread_once fast-path check and a few range/header reads per
 * pool free; on the default-on path a valid block returns 0 with no log, no
 * allocation, no lock of its own. Log output is capped: 200 WILDFREE lines,
 * then one summary line every 1000 hits; the saturating counter is printed on
 * every line.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <sys/system_properties.h>

#include "host_android.h"

#define WG_POOL_ARR     0xCA1EF0u   /* pool record array pointer (guest data) */
#define WG_POOL_STRIDE  0x48u
#define WG_REGION_CHUNK 0xC70u      /* first chunk header inside a TLSF region */
#define WG_LOG_CAP      200u
#define WG_SUMMARY_EVERY 1000u

static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static int s_enabled;               /* debug.korra.wildguard: 1 unless "0" */
static uint32_t s_hits;             /* saturating neutralised-free count */
static uint32_t s_logged;           /* WILDFREE lines emitted */

static void wg_init_props(void) {
    char v[PROP_VALUE_MAX] = {0};
    int len = __system_property_get("debug.korra.wildguard", v);
    /* Default ON; only an explicit "0" disables the guard. */
    s_enabled = !(len > 0 && v[0] == '0');
    ka_log("[wildguard] state enabled=%d (debug.korra.wildguard=0 disables)",
           s_enabled);
}

static int wg_on(void) {
    pthread_once(&s_once, wg_init_props);
    return s_enabled;
}

/* Saturating increment (different pools have different locks, so two wild
 * frees on different pools can race here). */
static uint32_t wg_inc_hits(void) {
    uint32_t old = __atomic_load_n(&s_hits, __ATOMIC_RELAXED);
    for (;;) {
        if (old == 0xFFFFFFFFu) return old;
        uint32_t nv = old + 1u;
        if (__atomic_compare_exchange_n(&s_hits, &old, nv, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return nv;
    }
}

/* Pool record VA for idx, only if the whole 0x44-byte record is inside the
 * committed guest heap. Reading 0xCA1EF0 itself is the engine's own mapped
 * .data global (the lifted body reads it at 0x828D92). */
static int wg_pool_rec(uint32_t pool_idx, uint32_t *out) {
    uint32_t end = ka_heap_commit_end();
    uint64_t rec;
    uint32_t arr;
    if (end <= KA_HEAP_BASE + 0x44u) return 0;
    arr = MEM32(WG_POOL_ARR);
    rec = (uint64_t)arr + (uint64_t)pool_idx * (uint64_t)WG_POOL_STRIDE;
    if (rec < (uint64_t)KA_HEAP_BASE) return 0;
    if (rec + 0x44u > (uint64_t)end) return 0;
    *out = (uint32_t)rec;
    return 1;
}

static void wg_log_wild(uint32_t pool_idx, uint32_t block, uint32_t hdr,
                        uint32_t size, const char *why, uint32_t total) {
    uint32_t slot = __atomic_fetch_add(&s_logged, 1u, __ATOMIC_RELAXED);
    if (slot < WG_LOG_CAP) {
        ka_log("[wildguard] WILDFREE pool=%u block=%08X size=%08X hdr=%08X "
               "-> nulled (queue-safe) reason=%s total=%u",
               pool_idx, block, size, hdr, why, total);
    } else if ((total % WG_SUMMARY_EVERY) == 0u) {
        ka_log("[wildguard] WILDFREE hits=%u (log capped at %u)",
               total, WG_LOG_CAP);
    }
}

/* Returns 1 when block is implausible and the free is to be neutralised (the
 * caller sets g_ebx = 0); 0 when the block looks valid (normal free path). */
uint32_t ka_wildguard_free_check(uint32_t pool_idx, uint32_t block) {
    const char *why = NULL;
    uint32_t hdr = 0u, size = 0u, rec = 0u, region;
    int have_rec = 0;
    if (!wg_on() || block == 0u) return 0;
    if ((block & 3u) != 0u) {
        why = "misaligned";
    } else {
        uint64_t end = (uint64_t)ka_heap_commit_end();
        if ((uint64_t)block < (uint64_t)KA_HEAP_BASE + 8u ||
            end < 4u || (uint64_t)block + 4u > end) {
            why = "range";
        } else {
            hdr = MEM32(block - 4u);
            size = hdr & ~3u;
            if (size < 12u || size > 0x10000000u) {
                why = "bad-size";
            } else {
                have_rec = wg_pool_rec(pool_idx, &rec);
                if (have_rec) {
                    region = MEM32(rec + 0x38u);
                    if (region != 0u &&
                        (uint64_t)region >= (uint64_t)KA_HEAP_BASE &&
                        (uint64_t)region + WG_REGION_CHUNK + 8u <= end &&
                        (uint64_t)block <
                            (uint64_t)region + WG_REGION_CHUNK + 8u) {
                        why = "below-region";
                    }
                }
            }
        }
    }
    if (!why) return 0;
    if (!have_rec) have_rec = wg_pool_rec(pool_idx, &rec);
    /* One-shot accounting credit: the nulled body will subtract size+4 = 4
     * from [pool_rec+0x40] after this shim returns; credit it now, under the
     * same pool lock. Do NOT correct at LeaveCS (would double-apply). */
    if (have_rec) MEM32(rec + 0x40u) += 4u;
    wg_log_wild(pool_idx, block, hdr, size, why, wg_inc_hits());
    return 1;
}
