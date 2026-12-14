/* pool_quarantine_android.c - writer-hunt instruments at the engine pool free.
 *
 *   adb shell setprop debug.korra.poolq 1        bounded quarantine ring
 *   adb shell setprop debug.korra.poolclass 1    post-lock classifier (next commit)
 *   adb shell setprop debug.korra.poolwild 1     implausible-block watch (q5 caller)
 *
 * The fault this hunts is the engine pool free (sub_00828D80 ->
 * coalesce sub_00829880 -> unlink sub_00829560) reading [NULL+4] because the
 * freed block's header says "previous chunk is free" (size bit 1) while the
 * link at [chunk] is 0. 303,104 device frees and 12,500 Windows frees had the
 * header correct at the free entry, so the writer of the zero has never been
 * observed. This file is the first writer-naming instrument from the advisory
 * bank (AI_STUDIO Q4 rank 2, "no-reuse quarantine"): it records every free
 * with a full-payload checksum - including [block + size - 4], the word that
 * becomes the next chunk's prev link - and re-checks it when the record is
 * evicted or when the process crashes.
 *
 * What it can name:
 *   - double free: the block is still on the quarantine ring and still free
 *     when it is freed again (both free call sites + tids are printed);
 *   - post-free 0-write (a1/a2): the payload checksum changes while the chunk
 *     is still the head of a free chunk of the same size, so the write happened
 *     after free(A) and before reuse. The mutation offset is reported when it
 *     is the critical tail word (the common shape); other offsets are reported
 *     as a payload checksum mismatch with the intact tail dump. Two fields are
 *     excluded from the victim hash because the allocator itself owns them on
 *     a free chunk: fd/bk at [block]/[block+4] (a bin insert with this chunk as
 *     head rewrites bk). The critical word [block+size-4] is included.
 *   - post-free payload write, offset-named (instrument (a),
 *     offset-naming session): at LeaveCS every record also takes per-16 B
 *     segment checksums over [block+8, block+8+cov) (cov <= 2048) plus a full
 *     word shadow for payloads with size-8 <= 256. Any eviction/crash mismatch
 *     then emits a [poolq] OFFSET line with pool/index/byte-offset/old/new
 *     (exact words for shadowed payloads; segment hashes + live words above
 *     256 B), ftid, the free-time ebp-chain attempt and atid. atid == 0 is a
 *     map miss (pre-enable alloc, table pressure, non-hooked alloc path),
 *     not a separate allocator.
 *   - reuse generation (2026-12-13): every record also keeps the alloc-map
 *     epoch of the allocation whose free it is (`aseq`; 0 = that allocation
 *     was the map miss that makes atid 0) and, per block, the allocations
 *     observed while the record is live (`regen`, saturated, with the newest
 *     one's epoch/tid/ret in ra=). A judged record is always still the same
 *     free chunk - any observed allocation retires it as REUSED before it can
 *     be judged - so a judge line prints `gen=` in words: same-free-chunk (the
 *     map knows this free's allocation and no reuse was seen: the payload
 *     change is a post-free write), unknown (aseq 0: the map missed the
 *     allocation, so the same ~5.5 % miss could have hidden a reuse and this
 *     line cannot exclude it) or live-alloc (the map still holds the block, so
 *     header and map disagree). The REUSED side - a reuse the hooks did see -
 *     is what regen/ra= report on the dump's ring tail, where REUSED records
 *     are printed. Judgement itself is unchanged and no guest memory is read
 *     after the free.
 *   - bad free argument (2026-12-13, the first test of every free): the block
 *     argument is compared with each record's still-free payload range
 *     [block, block+size). A block strictly inside one is an interior/reuse
 *     pointer freed as if it were a chunk start; the record is confirmed live
 *     (header free with the recorded size, next chunk's prev == this chunk with
 *     its prev-free bit set) before one [poolq] BADARG line is printed
 *     with the containing block/size/seq, the caller ([ebp+4]), the two frames
 *     above it, and the tid. Read-only, never withholds the free; the stats
 *     line carries `badarg=hits/checks`.
 *   - entry-side correlator (2026-12-13, dispatch-layer capture): the *caller*
 *     of the free is unreachable at this layer - a lifted call pushes the
 *     DEAD0000 dummy return and 0x00828D80 has no native32/RECOMP_HOOK site, so
 *     fret/from= stay empty (T1). The block argument, however, is already
 *     host-visible at the free's own EnterCriticalSection, before the guest
 *     writes the header, and it is bit-identical to the value the allocator
 *     inside uses (sub_008297E0: size = [block-4] & ~3). So one [poolq] ENTRY
 *     free line prints blk/idx/size plus the interior test's verdict for that
 *     same block, stamped with the free-event ordinal `fseq`. The line is
 *     printed only when the interior test ties this free to a live quarantined
 *     record - that is the case the writer hunt needs, and at the observed
 *     ~256 frees/s a line per free would spend PQ_LOG_CAP in under a second and
 *     leave the crash dump's fseq= without a matching ENTRY line. The
 *     record pushed at LeaveCS carries the same fseq and prints it on every
 *     line that names it (VICTIM/OFFSET/DOUBLE/tail), so blk+tid+fseq joins the
 *     pre-body value to the post-body record with no caller identity. The alloc
 *     side prints [poolq] ENTRY alloc with the fseq of the record its block
 *     retires, and the heap's SECOND pool allocator (0x00828FA0) feeds the same
 *     map/ring/ENTRY path plus its own log-only [poolq] SITE_FA line for its
 *     denominator. That site was T1's unconfirmed "third caller" of the free;
 *     verifier2 + sitefa proved from the lifted body
 *     (recomp_0054.c:91679-91764) that it is an allocator - pool index against
 *     0xCA1EF0 stride 0x48, EnterCS pool+0x20, (size, class, [pool+0x38]) into
 *     sub_00829980 (the bin helper the primary allocator calls at 91817),
 *     size+4 added to [pool+0x40], block returned in eax, and no call to
 *     sub_00828D80. Leaving it out of the map made every block it allocates
 *     look like a map miss (atid=0/aseq=0, gen=unknown) when it was later freed.
 *     All three lines carry their own PQ_LOG_CAP budget
 *     (logged/seen on the stats and dump lines), so none of them can spend the
 *     shared victim budget.
 *
 * What it deliberately does NOT do: it never prevents the guest allocator from
 * reusing a block (that would need a hook the host does not have - the free is
 * lifted guest code, not an import), and it never writes guest memory. A
 * record whose chunk is live again, whose size changed by a legitimate
 * coalesce/split, or whose next chunk no longer points back at it (absorbed by
 * a backward coalesce) is dropped as REUSED/STALE so a legal allocator write
 * can never be reported as a victim. The ring is a bounded FIFO: the oldest
 * record is verified on eviction, and the whole live ring is verified again
 * from the crash handler, so the fault state itself is always checked before
 * the tombstone is written.
 *
 * Geometry (re-derived on the Windows oracle 2026-11-27, re-checked against
 * the disassembly in this session): chunk = block - 8; [chunk] previous
 * physical chunk, [chunk+4] size (bit0 this-free, bit1 prev-free), fd/bk at
 * [block]/[block+4]; next = chunk + 4 + (size & ~3). The TLSF control block is
 * region = [pool+0x38]; its bins are at region + 0x74 + (fl*32+sl)*4 and the
 * first chunk header is at region + 0xC70 (sub_00829800: lea esi,[edi+0xC70]).
 * The pool record array is 0xCA1EF0, stride 0x48.
 *
 * Off by default: one cached-flag return on the free path when unset.
 *
 * The implausible-block watch (debug.korra.poolwild=1, q5-caller session) is
 * the third instrument in this file and the cheapest: at the free's own
 * EnterCriticalSection, after the header words are read, it judges the
 * (pool index, block) pair with guest-read-only checks - alignment, heap
 * range, header readability, size sanity (12..0x10000000, the quarantine's
 * own drop band), pool-index sanity, next-chunk arithmetic, and membership
 * of the chunk in the claimed pool's physical chain (first = region+0xC70,
 * next = chunk+4+(size&~3), the Q2 walk). A miss on any gate logs one
 * [poolwild] line with the reason, block, pool index, pool record, region,
 * header words, next chunk, cross-pool membership (wrong index vs wild),
 * the caller ([ebp+4]), the ebp-chain from= list, the tid, and the eight
 * argument-slot dwords at [ebp+8]. It never writes guest memory and never
 * clears size bit 1. Residual gap, stated plainly: a wild block whose header
 * happens to be sane (in-heap, plausible size, inside some region) does not
 * fire this watch - that shape is the quarantine's checksum, not this line.
 */
#define _GNU_SOURCE
/* <time.h> first: <sys/mman.h> pulls <sys/time.h> -> <linux/time.h>, which
 * #defines CLOCK_MONOTONIC and breaks time.h's own prototype if time.h comes
 * after it. */
#include <time.h>
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "host_android.h"

/* Not exposed by bionic's <sys/syscall.h> under NDK r28. */
#ifndef __NR_futex
#define __NR_futex 98
#endif
/* The two futex ops this file uses; <linux/futex.h> cannot be included (it
 * defines CLOCK_MONOTONIC as a macro and breaks <time.h>). */
#define PW_FUTEX_WAIT 0
#define PW_FUTEX_WAKE 1

#define PQ_FREE_FUNC   0x00828D80u
#define PQ_ALLOC_FUNC  0x00829000u
#define PQ_POOL_ARR    0xCA1EF0u
#define PQ_POOL_N      0xCA1EECu
#define PQ_POOL_STRIDE 0x48u
#define PQ_REGION_CHUNK 0xC70u     /* first chunk header inside the region */
#define PQ_RING        4096u       /* records kept; ~16 s at the observed rate */
#define PQ_AMAP        16384u      /* alloc-site map, open addressed */
#define PQ_AMAP_TOMB   1u          /* blocks are 8-aligned; 1 is a tombstone */
#define PQ_LOG_CAP     200u
#define PQ_STAT_EVERY  4096u
#define PQ_CSUM_CAP    (1u << 20)  /* hash at most 1 MiB + the last 4 KiB */
#define PQ_CSUM_TAIL   4096u
#define PQ_POOL_MAX    64u
/* Offset-naming (instrument (a)): per-16 B segment checksums plus a full word
 * shadow for small payloads. Segments cover [block+8, block+8+cov) with
 * cov = min(size-8, PQ_SEG_COV); larger payloads set trunc (the tail words
 * and the whole-payload sum still cover the far end). The shadow holds the
 * actual words for payloads with size-8 <= PQ_SHW*4, so a mismatch yields an
 * exact per-word offset plus old/new values; bigger payloads yield a 16 B
 * segment offset plus old/new segment hashes and the live words. */
#define PQ_SEG         128u            /* 128 x 16 B = 2048 B coverage */
#define PQ_SEG_COV     2048u
#define PQ_SHW         64u             /* 64 words = 256 B full shadow */

enum { PQ_REC_FREE = 1, PQ_REC_REUSED = 2, PQ_REC_STALE = 3, PQ_REC_VICTIM = 4 };

typedef struct {
    uint32_t seq;        /* 0 = empty slot */
    uint32_t fseq;       /* free ordinal: joins this record to its ENTRY line */
    uint32_t state;      /* PQ_REC_* */
    uint32_t idx;        /* pool index (sub_00828D80 arg0) */
    uint32_t pool;       /* 0xCA1EF0 + idx*0x48 */
    uint32_t block;      /* sub_00828D80 arg1 */
    uint32_t chunk;      /* block - 8 */
    uint32_t size;       /* header size & ~3 at the free's end */
    uint32_t hsize;      /* full header size word after the free */
    uint32_t next;       /* chunk + 4 + size */
    uint32_t nprev;      /* [next] after the free (== chunk) */
    uint32_t nsize;      /* [next+4] after the free */
    uint32_t ftid, fret, fsp;
    uint32_t atid, aret, asp;
    uint64_t sum;        /* FNV-1a over [block, block+size) */
    uint32_t tail[4];    /* last four payload words, for the victim line */
    uint32_t segsum[PQ_SEG]; /* per-16 B FNV-1a-32 over [block+8, block+8+cov) */
    uint32_t shadow[PQ_SHW]; /* word copies for size-8 <= PQ_SHW*4, else unused */
    uint16_t nseg;       /* segments stored */
    uint8_t  trunc;      /* 1 when size-8 exceeds PQ_SEG_COV */
    uint8_t  nshad;      /* shadow words stored (0 when the payload is big) */
    uint32_t ffrom[4];   /* free-time ebp-chain attempt (often empty: dummy ret) */
    uint8_t  nffrom;
    /* Reuse generation (2026-12-13). `aseq` is the alloc-map epoch of the
     * allocation whose free this record is (0 = that allocation was a map
     * miss, i.e. the same entry whose absence makes atid 0). `regen` counts the
     * allocations of this block observed while the record was live, with the
     * site of the newest one (raseq/ratid/raret). Any such observation
     * retires the record as REUSED, so these three are printed on the ring's
     * tail/dump lines, where REUSED records are shown; a record that is still
     * judged (state FREE) never saw one. Kept on the record because the map
     * entry is consumed by the free that created it. */
    uint32_t aseq;
    uint32_t regen;
    uint32_t raseq, ratid, raret;
} pq_rec;

typedef struct {
    uint32_t block;      /* 0 empty, PQ_AMAP_TOMB deleted */
    uint32_t seq;
    uint32_t tid, ret, sp;
} pq_amap;

typedef struct {
    int      active;
    int      classified;
    uint32_t idx, block, chunk, pool, region;
    uint32_t ftid, fret, fsp;
    uint32_t fseq;       /* free-event ordinal taken at the free's EnterCS */
    uint32_t atid, aret, asp, aseq;
    int      have_alloc;
    uint32_t h_prev, h_size;
    uint32_t ffrom[4];   /* ebp-chain at free entry (dummy returns => empty) */
    int      nffrom;
} pq_ctx;

static pq_rec  s_ring[PQ_RING];
static pq_amap s_amap[PQ_AMAP];
static uint32_t s_seq;        /* last allocated sequence */
static uint32_t s_pos;        /* push ordinal: total records ever pushed */
static uint32_t s_count;      /* records in the ring */
static uint32_t s_aseq;
/* Free-event ordinal: one per free the entry hook sees, taken before the guest
 * body runs, so it is stamped on the ENTRY line and on the record that free
 * pushes. It advances even when that record is dropped (merged) - the join is
 * "which free produced this record", not "which record". */
static uint32_t s_fe;

static int s_on = -1;         /* debug.korra.poolq, default 0 */
static int s_pw = -1;         /* debug.korra.poolwatch, default 0 */
static int s_cls = -1;        /* debug.korra.poolclass, default 0 */
static int s_wild = -1;       /* debug.korra.poolwild, default 0 */
static uint32_t s_cls_sample; /* debug.korra.poolclass.sample, 0 = suspect only */

/* Denominators. These are the point of the instrument as much as the victim
 * is: a clean run must still say how many frees it judged. */
static uint32_t s_frees, s_bit1, s_bit1_prev0, s_bit1_bad, s_live_tail;
static uint32_t s_pool_n[PQ_POOL_MAX];
static uint32_t s_rec, s_qreuse, s_qstale, s_qok, s_qbad, s_double, s_merged;
static uint32_t s_logged;
/* Classifier denominators (debug.korra.poolclass=1). */
static uint32_t s_cls_runs, s_cls_a, s_cls_b, s_cls_b3, s_cls_b4, s_cls_other;
/* Implausible-block watch denominators (debug.korra.poolwild=1). */
static uint32_t s_wild_checks, s_wild_hits;
/* Offset-naming denominators (instrument (a), under debug.korra.poolq=1). */
static uint32_t s_segrec, s_segshad, s_segtrunc, s_segloc, s_segword,
                s_segbeyond, s_segclean;
/* Reuse-generation denominators (under debug.korra.poolq=1): records whose
 * block was seen allocated again after the free, i.e. the records the writer
 * hunt cannot judge as "still the same free chunk". Saturated like the
 * 2026-12-08 reject counters. */
static uint32_t s_qgen;
/* Interior-pointer free watch (under debug.korra.poolq=1). `checks` counts
 * every free the test saw; `hits` counts reported interior frees. The last
 * logged tuple is kept so a repeated identical free cannot refill the log. */
static uint32_t s_badarg_checks, s_badarg_hits;
static uint32_t s_badarg_blk, s_badarg_in, s_badarg_seq;
/* Entry correlator (debug.korra.poolq=1): a covered free prints one ENTRY line,
 * every hooked allocation of either pool allocator one ENTRY alloc line, each
 * with its own PQ_LOG_CAP budget (`logged`), and the second allocator
 * (0x00828FA0, site FA) one SITE_FA line of its own. `seen` is the denominator,
 * so a run whose log budget was spent says how many frees/allocs it skipped. */
static uint32_t s_entry_seen, s_entry_logged;
static uint32_t s_aent_seen, s_aent_logged;
static uint32_t s_fa_seen, s_fa_logged;

/* Saturating increment: 0xFFFFFFFF stays the ceiling, so a long soak cannot
 * wrap a denominator to a small number. Same shape as the reject counters. */
static void pq_bump(uint32_t *c) { if (*c != 0xFFFFFFFFu) (*c)++; }

static __thread pq_ctx t_ctx;

/* ---- logging ------------------------------------------------------------ */

/* One line, one write: the crash handler and the free path must not depend on
 * stdio buffers, and a victim line must be on disk before the guest dies.
 * vsnprintf returns the length it WOULD have written, so writing n bytes from a
 * buffer it filled to size-1 reads past the buffer: the dump line's worst case
 * is ~654 chars (with the labelled ratios) against the old 640-byte buffer, not
 * reachable at realistic magnitudes but not safe either. Buffer raised to 768
 * AND n clamped; a clamped line keeps a newline so it cannot swallow the next
 * one. */
static void pq_line(const char *fmt, ...) {
    char buf[768];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof buf - 1) {
        n = (int)sizeof buf - 1;
        if (n > 0 && buf[n - 1] != '\n') buf[n - 1] = '\n';
    }
    if (n > 0) {
        ssize_t w = write(2, buf, (size_t)n);
        (void)w;
    }
}

static void pq_read_props(void) {
    char v[PROP_VALUE_MAX] = {0};
    __system_property_get("debug.korra.poolq", v);
    s_on = (v[0] == '1') ? 1 : 0;
    v[0] = 0;
    __system_property_get("debug.korra.poolclass", v);
    s_cls = (v[0] == '1') ? 1 : 0;
    v[0] = 0;
    __system_property_get("debug.korra.poolclass.sample", v);
    s_cls_sample = v[0] ? (uint32_t)strtoul(v, NULL, 10) : 0;
    v[0] = 0;
    __system_property_get("debug.korra.poolwild", v);
    s_wild = (v[0] == '1') ? 1 : 0;
    ka_log("[poolq] state q=%d class=%d sample=%u ring=%u wild=%d", s_on, s_cls,
           s_cls_sample, PQ_RING, s_wild);
}

static int pq_on(void) {
    if (s_on < 0) pq_read_props();
    return s_on;
}

static int pq_cls(void) {
    if (s_cls < 0) pq_read_props();
    return s_cls;
}

static int pq_wild(void) {
    if (s_wild < 0) pq_read_props();
    return s_wild;
}

/* ---- safe reads and geometry ------------------------------------------- */

static int pq_readable(uint32_t va, uint32_t n) {
    uint32_t end = va + n;
    if (!va || end < va) return 0;
    if (va >= KA_IMAGE_BASE && end <= KA_IMAGE_BASE + ka_pe_span()) return 1;
    if (va >= KA_HEAP_BASE && end <= ka_heap_commit_end()) return 1;
    if (va >= 0xC0000000u && end <= 0xD0000000u) return 1;   /* guest stacks */
    return 0;
}

static uint32_t pq_word(uint32_t va) {
    return pq_readable(va, 4) ? MEM32(va) : 0;
}

/* The free's header link is a chunk address: aligned, in the heap, below the
 * chunk it is linked from. Never dereferenced by this test. */
static int pq_plausible_prev(uint32_t block, uint32_t p) {
    return p && (p & 3u) == 0u && p >= KA_HEAP_BASE && p < KA_HEAP_END &&
           p + 8u <= block;
}

/* The unlink's bin derivation (sub_00829560 / sub_008293E0): sizes < 0x80 use
 * size>>2; larger use (msb-6)*32 + ((size >> (msb-5)) ^ 0x20). */
static int32_t pq_bin_of(uint32_t size) {
    uint32_t msb = 0;
    if (!size) return -1;
    if (size < 0x80u) return (int32_t)(size >> 2);
    while (msb < 31u && (size >> (msb + 1u))) msb++;
    return (int32_t)(((msb - 6u) * 32u) + ((size >> (msb - 5u)) ^ 0x20u));
}

/* FNV-1a over the payload that is NOT allocator-owned while the chunk is
 * free, always including the 4 bytes at [block+size-4] - the next chunk's
 * prev link, the word the fault's zero-write is believed to hit.
 *
 * The first two payload words are fd/bk on a free chunk, and a bin insert
 * with this chunk as the current head legitimately updates bk: hashing them
 * would report the allocator's own link maintenance as a writer. They are
 * kept as data in the record (link fields) but not judged. Large blocks hash
 * the head and the tail; the tail always carries the critical word. */
static uint64_t pq_sum(uint32_t block, uint32_t size) {
    uint64_t h = 1469598103934665603ull;
    uint32_t i, n = size;
    h ^= (uint64_t)size;
    h *= 1099511628211ull;
    for (i = 8u; i + 4u <= n && i < PQ_CSUM_CAP; i += 4u) {
        h ^= (uint64_t)MEM32(block + i);
        h *= 1099511628211ull;
    }
    if (n > PQ_CSUM_CAP) {
        uint32_t lo = n > PQ_CSUM_TAIL ? n - PQ_CSUM_TAIL : 0;
        lo &= ~3u;
        if (lo < 8u) lo = 8u;
        for (i = lo; i + 4u <= n; i += 4u) {
            h ^= (uint64_t)MEM32(block + i);
            h *= 1099511628211ull;
        }
    }
    return h;
}

/* FNV-1a-32 over the four words of one 16 B segment at [block+8+seg*16].
 * Same skip as pq_sum (fd/bk excluded: segments start at payload offset 8).
 * Caller guarantees readability of the segment. */
static uint32_t pq_seg_hash(uint32_t block, uint32_t seg) {
    uint32_t h = 2166136261u, w;
    uint32_t base = block + 8u + seg * 16u;
    w = MEM32(base);        h ^= w; h *= 16777619u;
    w = MEM32(base + 4u);   h ^= w; h *= 16777619u;
    w = MEM32(base + 8u);   h ^= w; h *= 16777619u;
    w = MEM32(base + 12u);  h ^= w; h *= 16777619u;
    return h;
}

/* ---- allocation-site map ------------------------------------------------ */

/* Open addressing with tombstones. The allocator's LeaveCriticalSection has
 * the returned block in EDI; the map keeps the allocation call site for the
 * free record (one of the two stacks a victim must name). A miss is not an
 * error: the allocation hook does not see every block on the device (the
 * 2026-11-27 watch covered 94.5 %). */
static pq_amap *pq_amap_find(uint32_t block, int insert) {
    uint32_t h = (block >> 4) & (PQ_AMAP - 1u);
    pq_amap *tomb = NULL;
    uint32_t i;
    for (i = 0; i < 256u; i++) {
        pq_amap *e = &s_amap[(h + i) & (PQ_AMAP - 1u)];
        if (e->block == block) return e;
        if (e->block == PQ_AMAP_TOMB) { if (!tomb) tomb = e; continue; }
        if (!e->block) {
            if (!insert) return NULL;
            return tomb ? tomb : e;
        }
    }
    return (insert && tomb) ? tomb : NULL;
}

/* Returns the epoch the new entry got, 0 when the table had no slot: the
 * caller stores it with the reuse it just observed, so the epoch on a record
 * is the entry's own and not whatever s_aseq happens to hold. */
static uint32_t pq_amap_put(uint32_t block) {
    pq_amap *e = pq_amap_find(block, 1);
    if (!e) return 0;
    e->block = block;
    e->seq = ++s_aseq;
    e->tid = ka_guest_tid();
    e->ret = pq_word(g_ebp + 4u);
    e->sp = g_esp;
    return e->seq;
}

static int pq_amap_take(uint32_t block, pq_ctx *c) {
    pq_amap *e = pq_amap_find(block, 0);
    if (!e) return 0;
    c->have_alloc = 1;
    c->atid = e->tid;
    c->aret = e->ret;
    c->asp = e->sp;
    c->aseq = e->seq;      /* the epoch this free retires */
    memset(e, 0, sizeof *e);
    e->block = PQ_AMAP_TOMB;
    return 1;
}

/* Reuse-generation verdict for a judge line (VICTIM/OFFSET). Host-only: it
 * reads the quarantine's own map, never guest memory (the free already took
 * every guest word the record needs). The map is the free's own inverse -
 * pq_amap_take removes the block's entry when it is freed - so an entry for
 * this block at judgement time can only come from an allocation AFTER this
 * record was pushed (live-alloc: header and map disagree, worth a line).
 * Otherwise the record's own `aseq` decides between the two cases the old
 * `atid=0` could not: the map knows the allocation behind this free
 * (same-free-chunk, so no reuse happened and the payload change is a post-free
 * write), or it missed that allocation (unknown, so the same ~5.5 % miss could
 * also have hidden a reuse and nothing here can exclude it). `regen` is not
 * consulted: a record that saw an allocation is retired REUSED before it can
 * be judged, so it is reported on the tail/dump lines instead. */
static void pq_gen_str(const pq_rec *r, char *out, size_t cap) {
    pq_amap *e = pq_amap_find(r->block, 0);
    if (e) {
        snprintf(out, cap, "live-alloc(tid=%u seq=%u ret=%08X)", e->tid, e->seq,
                 e->ret);
    } else if (r->aseq) {
        snprintf(out, cap, "same-free-chunk(aseq=%u)", r->aseq);
    } else {
        snprintf(out, cap, "unknown(aseq=0,map-miss)");
    }
}

/* ---- the ring ----------------------------------------------------------- */

/* Offset-naming pass (instrument (a)): the whole-payload sum already told us
 * the chunk changed after free(A). Localize it. For shadowed payloads this is
 * an exact per-word offset with old/new words; for bigger ones it is the
 * first differing 16 B segment with old/new segment hashes and the live
 * words. Emits one [poolq] OFFSET line sharing the VICTIM log budget.
 * Read-only: recomputes hashes and re-reads the live payload, never writes. */
static void pq_locate(pq_rec *r, const char *why) {
    uint32_t i, ndiff = 0, first = 0;
    char fb[96], gs[96];
    int fl = 0, k;
    for (k = 0; k < r->nffrom && fl < (int)sizeof fb - 9; k++)
        fl += snprintf(fb + (size_t)fl, sizeof fb - (size_t)fl, "%s%08X",
                       k ? "," : "", r->ffrom[k]);
    fb[fl] = 0;
    pq_gen_str(r, gs, sizeof gs);
    if (!r->nseg) {
        if (s_logged < PQ_LOG_CAP) {
            s_logged++;
            pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                    "kind=noseg "
                    "ftid=%u fret=%08X from=%s atid=%u gen=%s\n",
                    why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                    r->ftid, r->fret, r->nffrom ? fb : "-", r->atid, gs);
        }
        return;
    }
    if (r->nshad) {
        /* Exact word diff over the shadow. */
        uint32_t nw = (r->size - 8u) / 4u, w, nwdiff = 0, wfirst = 0;
        uint32_t wold = 0, wnew = 0;
        if (nw > PQ_SHW) nw = PQ_SHW;
        for (w = 0; w < nw; w++) {
            uint32_t live = pq_word(r->block + 8u + w * 4u);
            if (live != r->shadow[w]) {
                if (!nwdiff) { wfirst = w; wold = r->shadow[w]; wnew = live; }
                nwdiff++;
            }
        }
        if (nwdiff) {
            s_segloc++;
            s_segword++;
            if (s_logged < PQ_LOG_CAP) {
                s_logged++;
                pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                        "kind=word off=%u old=%08X new=%08X n=%u ftid=%u "
                        "fret=%08X from=%s atid=%u gen=%s\n",
                        why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                        8u + wfirst * 4u, wold, wnew, nwdiff, r->ftid,
                        r->fret, r->nffrom ? fb : "-", r->atid, gs);
            }
        } else {
            /* Whole sum differs but every shadowed word matches: the change
             * is outside the shadow window (trunc) or in fd/bk (excluded by
             * design: a bin insert with this chunk as head rewrites bk). */
            if (r->trunc) s_segbeyond++;
            else s_segclean++;
            if (s_logged < PQ_LOG_CAP) {
                s_logged++;
                pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                        "kind=%s ftid=%u fret=%08X from=%s atid=%u gen=%s\n",
                        why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                        r->trunc ? "beyond-shadow" : "shadow-clean",
                        r->ftid, r->fret, r->nffrom ? fb : "-", r->atid, gs);
            }
        }
        return;
    }
    /* Segment diff for payloads too big to shadow. */
    for (i = 0; i < r->nseg; i++) {
        if (pq_seg_hash(r->block, i) != r->segsum[i]) {
            if (!ndiff) first = i;
            ndiff++;
        }
    }
    if (ndiff) {
        uint32_t base = r->block + 8u + first * 16u;
        s_segloc++;
        if (s_logged < PQ_LOG_CAP) {
            s_logged++;
            pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                    "kind=seg off=%u old=%08X new=%08X n=%u "
                    "live=%08X,%08X,%08X,%08X "
                    "ftid=%u fret=%08X from=%s atid=%u gen=%s\n",
                    why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                    8u + first * 16u, r->segsum[first],
                    pq_seg_hash(r->block, first), ndiff,
                    pq_word(base), pq_word(base + 4u),
                    pq_word(base + 8u), pq_word(base + 12u),
                    r->ftid, r->fret, r->nffrom ? fb : "-", r->atid, gs);
        }
    } else if (r->trunc) {
        s_segbeyond++;
        if (s_logged < PQ_LOG_CAP) {
            s_logged++;
            pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                    "kind=beyond-window ftid=%u fret=%08X from=%s atid=%u "
                    "gen=%s\n",
                    why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                    r->ftid, r->fret, r->nffrom ? fb : "-", r->atid, gs);
        }
    } else {
        s_segclean++;
        if (s_logged < PQ_LOG_CAP) {
            s_logged++;
            pq_line("[poolq] OFFSET %s seq=%u fseq=%u blk=%08X sz=%u idx=%u "
                    "kind=seg-clean ftid=%u fret=%08X from=%s atid=%u gen=%s\n",
                    why ? why : "?", r->seq, r->fseq, r->block, r->size, r->idx,
                    r->ftid, r->fret, r->nffrom ? fb : "-", r->atid, gs);
        }
    }
}

/* Is the record's chunk still a standalone free chunk of the same size at the
 * same place in the physical chain?
 *
 * This is the guard that separated 200 false "victims" from a writer on the
 * first validation run: the checksum deliberately includes [block+size-4],
 * the next chunk's prev link, and a legitimate coalesce of the *previous*
 * chunk rewrites exactly that word and unlinks the chunk's fd/bk. The record
 * was created only when the free of this block left it the head of the
 * resulting free chunk ([next] == chunk), so:
 *   - a later backward coalesce makes [next] point at the new predecessor;
 *   - a later forward coalesce changes this chunk's size;
 *   - an allocation clears this chunk's bit 0 (or, for the next chunk, its
 *     own prev-free bit, at [next+4]).
 * Only a chunk that is still free, still the same size, still the head of its
 * merged chunk, and still believed free by its neighbour can be a victim of a
 * post-free write. Returns 1 verified, 0 not verifiable (dropped), -1 victim. */
static int pq_verify_rec(pq_rec *r, const char *why) {
    uint32_t hs;
    if (r->state != PQ_REC_FREE) return 0;
    hs = pq_word(r->chunk + 4u);
    if (!(hs & 1u)) {
        r->state = PQ_REC_REUSED;      /* live again: legitimate reuse */
        s_qreuse++;
        /* Reuse generation: the block left the free state, so whoever
         * allocated it was not seen by the alloc hook (a map/ring miss). That
         * is still a generation advance, and the tail line reports it. */
        pq_bump(&r->regen);
        pq_bump(&s_qgen);
        return 0;
    }
    if ((hs & ~3u) != r->size) {
        r->state = PQ_REC_STALE;       /* split or coalesced */
        s_qstale++;
        return 0;
    }
    if (pq_word(r->next) != r->chunk || !(pq_word(r->next + 4u) & 2u)) {
        r->state = PQ_REC_STALE;       /* absorbed by a neighbour coalesce */
        s_qstale++;
        return 0;
    }
    if (!pq_readable(r->block, r->size)) {
        r->state = PQ_REC_STALE;
        s_qstale++;
        return 0;
    }
    if (pq_sum(r->block, r->size) == r->sum) {
        s_qok++;
        return 1;
    }
    s_qbad++;
    r->state = PQ_REC_VICTIM;
    if (s_logged < PQ_LOG_CAP) {
        uint32_t tail0 = pq_word(r->block + r->size - 4u);
        char gs[96];
        s_logged++;
        pq_gen_str(r, gs, sizeof gs);
        pq_line("[poolq] VICTIM %s blk=%08X chunk=%08X sz=%u pool=%08X "
                "next=%08X nprev=%08X nsize=%08X hdr=%08X tail0=%08X was=%08X "
                "mutation=%s ftid=%u fstack=%08X/%08X/%08X "
                "atid=%u astack=%08X/%08X/%08X aseq=%u gen=%s "
                "seq=%u fseq=%u\n",
                why ? why : "?", r->block, r->chunk, r->size, r->pool,
                r->next, r->nprev, r->nsize, r->hsize, tail0, r->tail[0],
                (tail0 != r->tail[0]) ? "tail-4" : "payload",
                r->ftid, pq_word(r->fsp), pq_word(r->fsp + 4u),
                pq_word(r->fsp + 8u), r->atid, pq_word(r->asp),
                pq_word(r->asp + 4u), pq_word(r->asp + 8u), r->aseq,
                gs, r->seq, r->fseq);
    }
    /* Offset-naming pass: same record, still judged above, so the offsets
     * below belong to the same still-free/same-size chunk. */
    pq_locate(r, why);
    return -1;
}

/* Slot = the push ordinal, not the free sequence: pq_rec.seq skips values
 * (a dropped/merged record still consumes one), so `seq % PQ_RING` can land on
 * a live record. s_pos counts pushes only, and at full ring it wraps onto the
 * oldest slot - exactly the record about to be evicted - so the verification
 * and the overwrite name the same slot. */
static void pq_ring_push(pq_rec *r) {
    uint32_t slot = s_pos % PQ_RING;
    if (s_count >= PQ_RING) {
        pq_rec *old = &s_ring[slot];
        /* Verify the record being evicted: a record still free with an
         * unchanged size and chain position can only differ because someone
         * wrote it after free(A). Then overwrite that same slot. */
        (void)pq_verify_rec(old, "evict");
        s_count--;
    }
    s_ring[slot] = *r;
    s_pos++;
    s_count++;
}

/* Rejected-pointer denominators from the three heap-bounded predicates
 * (memory_android.c pool_ok, kernel32_android.c slot_is_pool,
 * pool_guard_android.c's free guard). Each returns the total rejects at its
 * branch and writes the subset whose pointer landed in 0x60000000..0xE0000000,
 * the band inside the 4 GiB reservation that is PROT_NONE: if that band is
 * reached at all, these denominators are the only place a run says so.
 * Declared locally because host_android.h is comment-only in this commit. */
extern uint32_t ka_pool_ok_rejects(uint32_t *band);
extern uint32_t ka_slot_rejects(uint32_t *band);
extern uint32_t ka_pool_guard_rejects(uint32_t *band);

static void pw_stats_line(char *buf, size_t cap);

static void pq_stats(void) {
    uint32_t pok_n, pok_b = 0, slot_n, slot_b = 0, guard_n, guard_b = 0;
    char xb[24];
    /* rgen only exists under debug.korra.poolq=1, and this line is also
     * printed when only poolwild/poolwatch armed it (the caller's
     * `(wild || won) && !qon` branch): print the field only when the ring is
     * live, so a 0 cannot be read as "no reuse happened". */
    xb[0] = 0;
    if (pq_on()) snprintf(xb, sizeof xb, " rgen=%u", s_qgen);
    ka_log("[poolq] stats frees=%u bit1=%u bit1_prev0=%u bit1_bad=%u "
           "live_tail=%u rec=%u merged=%u reuse=%u stale=%u ver_ok=%u "
           "ver_bad=%u double=%u ring=%u class=%u(a=%u b=%u b3=%u b4=%u "
           "other=%u) wild=%u/%u(chk/hit) seg=%u(shad=%u trunc=%u loc=%u "
           "word=%u beyond=%u clean=%u badarg=%u/%u(hit/chk) "
           "entry=%u/%u aent=%u/%u fa=%u/%u(log/seen)%s)",
           s_frees, s_bit1, s_bit1_prev0, s_bit1_bad,
           s_live_tail, s_rec, s_merged, s_qreuse, s_qstale,
           s_qok, s_qbad, s_double, s_count, s_cls_runs, s_cls_a, s_cls_b,
           s_cls_b3, s_cls_b4, s_cls_other, s_wild_checks, s_wild_hits,
           s_segrec, s_segshad, s_segtrunc, s_segloc, s_segword,
           s_segbeyond, s_segclean, s_badarg_hits, s_badarg_checks,
           s_entry_logged, s_entry_seen, s_aent_logged, s_aent_seen,
           s_fa_logged, s_fa_seen, xb);
    /* Sequenced, not nested in one call: reading pok_b in the same argument
     * list as ka_pool_ok_rejects(&pok_b) has unspecified evaluation order. */
    pok_n = ka_pool_ok_rejects(&pok_b);
    slot_n = ka_slot_rejects(&slot_b);
    guard_n = ka_pool_guard_rejects(&guard_b);
    ka_log("[poolq] rejects pool_ok=%u/%u slot=%u/%u guard=%u/%u "
           "(band/total; band=PROT_NONE 0x60000000-0xE0000000 less the "
           "0xC0000000 stack window)",
           pok_n, pok_b, slot_n, slot_b, guard_n, guard_b);
    if (s_pw == 1) {
        char pwbuf[256];
        pw_stats_line(pwbuf, sizeof pwbuf);
        ka_log("%s", pwbuf);
    }
}

/* ---- post-lock classifier (Q2) ----------------------------------------- */

/* Is `want` on the bin list headed at region+0x74+bin*4? The list is circular
 * with the region as its sentinel; nodes have fd at +8. Bounded and
 * range-checked: a corrupted link is data, never a dereference. */
static int pq_on_bin(uint32_t region, int32_t bin, uint32_t want) {
    uint32_t headva, head, n;
    int k = 0;
    if (bin < 0 || bin >= 768 || !want) return 0;
    headva = region + 0x74u + (uint32_t)bin * 4u;
    if (!pq_readable(headva, 4u)) return 0;
    head = MEM32(headva);
    n = head;
    while (n != region && k < 4096) {
        if (n == want) return 1;
        if ((n & 3u) || !pq_readable(n, 0x10u)) return 0;
        n = MEM32(n + 8u);
        if (n == head) break;
        k++;
    }
    return 0;
}

/* The Q2 sequence, run under the pool lock (immediately after the free's
 * EnterCriticalSection) and again from the crash handler on the same
 * thread-local record. Read-only: it never clears bit 1 or writes anything.
 *
 * The state that needs explaining is exactly "size bit 1 set and the header
 * link is 0 or not a chunk". B's own fields cannot separate a genuinely-free
 * predecessor from a live one (B->bit1 is only B's cached copy of A's state),
 * so walk the physical chain from the region's first chunk:
 *   first = region + 0xC70 (sub_00829800) and
 *   next  = chunk + 4 + (size & ~3).
 * The chunk after the last one has size 0 and terminates the walk. */
static void pq_classify(const char *why) {
    pq_ctx *c = &t_ctx;
    uint32_t hp, hs, region, first, cur, prev = 0, steps = 0, found = 0;
    uint32_t bad = 0, a = 0, asz = 0, abit = 0, adj = 0, bnext = 0;
    uint32_t bnprev = 0, bnsize = 0;
    int32_t abin = -1;
    int alinked = 0, suspect;
    const char *cls = "none";
    if (!pq_cls() || !c->active || !pq_readable(c->block - 8u, 12u)) return;
    if (c->classified && why && why[0] == 'p') return;   /* once per postlock */
    hp = MEM32(c->block - 8u);
    hs = MEM32(c->block - 4u);
    suspect = (hs & 2u) && (!hp || !pq_plausible_prev(c->block, hp));
    if (!suspect) {
        if (!s_cls_sample || (s_frees % s_cls_sample) != 0u) return;
        cls = "sample";
    }
    c->classified = 1;
    region = c->region;
    if (!region && pq_readable(c->pool, 4u)) region = MEM32(c->pool + 0x38u);
    if (!region || !pq_readable(region, PQ_REGION_CHUNK + 8u)) {
        s_cls_other++;
        if (s_logged < PQ_LOG_CAP) {
            s_logged++;
            pq_line("[poolclass] %s%s idx=%u blk=%08X pool=%08X region=%08X "
                    "pre=%08X/%08X BAD-region tid=%u\n", why, cls,
                    c->idx, c->block, c->pool, region, hp, hs, c->ftid);
        }
        return;
    }
    first = region + PQ_REGION_CHUNK;
    cur = first;
    while (steps < 200000u) {
        uint32_t sz, span, nxt;
        steps++;
        if (cur == c->chunk) { found = 1; break; }
        if (cur > c->chunk) break;                 /* skipped over B */
        if ((cur & 3u) || !pq_readable(cur, 8u)) { bad = 1; break; }
        sz = MEM32(cur + 4u);
        span = sz & ~3u;
        if (!span) break;                          /* terminator chunk */
        nxt = cur + 4u + span;
        if (nxt <= cur || nxt > KA_HEAP_END) { bad = 1; break; }
        prev = cur;
        cur = nxt;
    }
    if (found) {
        if (!prev) {
            cls = "b4-head";
        } else {
            a = prev;
            asz = pq_word(a + 4u);
            abit = asz & 1u;
            adj = (a + 4u + (asz & ~3u) == c->chunk) ? 1u : 0u;
            abin = pq_bin_of(asz & ~3u);
            if (!adj) {
                cls = "walk-bad";
            } else if (abit == 0u) {
                cls = "b-live";
            } else {
                alinked = pq_on_bin(region, abin, a);
                cls = alinked ? "a-free" : "a-unlinked";
            }
        }
    } else {
        cls = bad ? "walk-bad"
                  : (c->chunk < first ? "before-first" : "b3-interior");
    }
    bnext = c->chunk + 4u + (hs & ~3u);
    if (pq_readable(bnext, 8u)) {
        bnprev = MEM32(bnext);
        bnsize = MEM32(bnext + 4u);
    }
    if (suspect) {
        s_cls_runs++;
        if (!strcmp(cls, "a-free") || !strcmp(cls, "a-unlinked")) s_cls_a++;
        else if (!strcmp(cls, "b-live")) s_cls_b++;
        else if (!strcmp(cls, "b3-interior")) s_cls_b3++;
        else if (!strcmp(cls, "b4-head")) s_cls_b4++;
        else s_cls_other++;
    }
    if (s_logged < PQ_LOG_CAP) {
        s_logged++;
        pq_line("[poolclass] %s%s suspect=%d idx=%u blk=%08X chunk=%08X "
                "pre=%08X/%08X pool=%08X region=%08X first=%08X found=%u "
                "steps=%u A=%08X asz=%08X abit=%u adj=%u abin=%d alink=%d "
                "Bnext=%08X bnprev=%08X bnsize=%08X freeb=%08X "
                "frees=%u bit1=%u tid=%u\n",
                why ? why : "?", cls, suspect, c->idx, c->block, c->chunk,
                hp, hs, c->pool, region, first, found, steps, a, asz, abit,
                adj, abin, alinked, bnext, bnprev, bnsize,
                pq_word(c->pool + 0x40u), s_frees, s_bit1, c->ftid);
    }
}

/* ---- implausible-block watch (q5 caller) ---------------------------------- */

static int pq_in_image(uint32_t va) {
    uint32_t span = ka_pe_span();
    return span != 0u && va >= KA_IMAGE_BASE && va < KA_IMAGE_BASE + span;
}

/* 1 if chunk is on pool's physical chain. Bounded and read-only: the walk is
 * the Q2 forward walk (first = region+0xC70, next = chunk+4+(size&~3),
 * terminator size 0). Never dereferences an unchecked address. */
static int pq_chunk_in_pool(uint32_t pool, uint32_t chunk) {
    uint32_t region, first, cur, steps = 0;
    if (!pq_readable(pool, 0x44u)) return 0;
    region = MEM32(pool + 0x38u);
    if (!region || !pq_readable(region, PQ_REGION_CHUNK + 8u)) return 0;
    first = region + PQ_REGION_CHUNK;
    cur = first;
    while (steps++ < 200000u) {
        uint32_t sz, span, nxt;
        if (cur == chunk) return 1;
        if (cur > chunk) return 0;
        if ((cur & 3u) || !pq_readable(cur, 8u)) return 0;
        sz = MEM32(cur + 4u);
        span = sz & ~3u;
        if (!span) return 0;   /* terminator: past the last chunk */
        nxt = cur + 4u + span;
        if (nxt <= cur || nxt > KA_HEAP_END) return 0;
        cur = nxt;
    }
    return 0;
}

/* Walk the ebp chain from this frame, collecting up to cap return VAs that
 * look like guest code. from[0] is the free's own caller ([ebp+4]). */
static int pq_from_chain(uint32_t fp, uint32_t *out, int cap) {
    int n = 0;
    while (n < cap) {
        uint32_t ret, next;
        if (!pq_readable(fp, 8u)) break;
        ret = MEM32(fp + 4u);
        if (!pq_in_image(ret)) break;
        out[n++] = ret;
        next = MEM32(fp);
        if (!next || next == fp) break;
        fp = next;
    }
    return n;
}

/* Judge one (pool index, block) pair at the free entry. Read-only: header
 * words, the claimed pool's record/region, the argument slots and the ebp
 * chain. One [poolwild] line per implausible free, capped with the shared
 * log budget; the hit counter is uncapped so a clean run still states its
 * denominator (0 hits over N checks). */
static void pq_wild_check(const pq_ctx *c, uint32_t hp, uint32_t hs) {
    uint32_t block = c->block, chunk = c->chunk, idx = c->idx;
    uint32_t size, next, a[8], from[8];
    const char *reason = NULL;
    int nfrom = 0, i, member = -1;
    char fb[96], mb[16];
    const char *ms;
    int have_pool;
    if (block == 0u) return;   /* legal early return: the guest je's on NULL */
    s_wild_checks++;
    size = hs & ~3u;
    next = chunk + 4u + size;
    have_pool = c->pool != 0u && pq_readable(c->pool, 0x44u);
    if ((block & 3u) != 0u) reason = "misaligned";
    else if (block < KA_HEAP_BASE || block >= KA_HEAP_END) reason = "outside-heap";
    else if (!pq_readable(block - 8u, 12u)) reason = "unreadable";
    else if (size < 12u || size > 0x10000000u) reason = "bad-size";
    else if (idx >= PQ_POOL_MAX) reason = "bad-index";
    else if (c->pool != 0u && !have_pool) reason = "bad-poolrec";
    else if (next <= chunk || next > KA_HEAP_END) reason = "next-escapes";
    else if (c->pool != 0u && !pq_chunk_in_pool(c->pool, chunk)) reason = "outside-region";
    if (!reason) return;
    s_wild_hits++;
    /* Cross-pool scan: a chunk owned by another pool is a wrong index, a
     * chunk owned by none is wild. Rare path (only on a hit). */
    if (pq_readable(PQ_POOL_ARR, 4u)) {
        uint32_t arr = MEM32(PQ_POOL_ARR);
        uint32_t n = pq_readable(PQ_POOL_N, 4u) ? MEM32(PQ_POOL_N) : PQ_POOL_MAX;
        if (n > PQ_POOL_MAX) n = PQ_POOL_MAX;
        for (i = 0; i < (int)n; i++) {
            uint32_t p = arr + (uint32_t)i * PQ_POOL_STRIDE;
            if (p == c->pool) continue;
            if (pq_chunk_in_pool(p, chunk)) { member = i; break; }
        }
    }
    for (i = 0; i < 8; i++) a[i] = pq_word(g_ebp + 8u + (uint32_t)i * 4u);
    nfrom = pq_from_chain(g_ebp, from, 8);
    {
        int fl = 0, k;
        for (k = 0; k < nfrom && fl < (int)sizeof fb - 9; k++)
            fl += snprintf(fb + (size_t)fl, sizeof fb - (size_t)fl, "%s%08X",
                           k ? "," : "", from[k]);
        fb[fl] = 0;
    }
    if (member >= 0) {
        snprintf(mb, sizeof mb, "%d", member);
        ms = mb;
    } else {
        ms = "none";
    }
    if (s_logged < PQ_LOG_CAP) {
        s_logged++;
        pq_line("[poolwild] %s blk=%08X idx=%u pool=%08X region=%08X size=%08X "
                "pre=%08X/%08X next=%08X member=%s caller=%08X from=%s tid=%u "
                "a=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X\n",
                reason, block, idx, c->pool, c->region, size,
                hp, hs, next, ms, c->fret, nfrom ? fb : "-",
                c->ftid, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    }
}

/* ---- page watch: the writer PC (mprotect + fast re-protect) ------------- */
/* Two mechanisms were measured on the S24 on 2026-12-08 before this one:
 *   - the prescribed single-step re-arm is NOT available: a SIGSEGV handler
 *     that sets PSTATE.SS (bit 21) in the signal context never gets SIGTRAP -
 *     the store retires (segv=1 trap=0, with and without PSTATE.SSBS cleared);
 *   - perf_event HW write breakpoints work for a shell process (sigtrap
 *     unsupported: EINVAL; SIGIO ring samples + MODIFY_ATTRIBUTES do work) but
 *     NOT for this app: every perf_event_open on every thread of the app fails
 *     (one production run: arms=718, thr=0, openfail=63 per arm), while the
 *     same binary opened the event under the shell domain. SELinux, not the
 *     kernel knob (perf_event_paranoid=-1).
 * So the watch is the page mechanism the task prescribed, with the re-arm that
 * is actually available: unprotect on the fault, and a spinner thread that
 * re-protects after a short grace window (the store retires in nanoseconds, so
 * 20 us is ample). No single-step, no perf, no guest write, no block withheld.
 *
 * Shape: at the free's LeaveCS (same hook as the quarantine) a pool-3 free in
 * 0x221E0000..0x22200000 with size in {24,28,32,44,64} that left the block the
 * head of a free chunk becomes a watch record; its page is mprotected RO. A
 * store into [block, block+16) faults; the handler runs on the writing thread
 * (so tid and pc are exact), logs [pw] HIT with the instruction, the old word,
 * the guest function and the block's state, unprotects and lets the store
 * retire; the spinner re-protects and logs [pw] NEW with the landed value.
 * A store anywhere else on a watched page (a neighbour chunk: ~62 small chunks
 * per 4 KiB page here) is counted and stepped over the same way; the grace
 * window is the only path by which a write can be missed, and `winmax` says how
 * long it ran. The watch is dropped when the block is allocated or freed again.
 * Eight records, one mechanism, `debug.korra.poolwatch=1`. */
#define PW_LO          0x221E0000u
#define PW_HI          0x22200000u
#define PW_RECS        8u
#define PW_PAGES       32u
#define PW_LOG_CAP     64u
#define PW_OFF         8u
#define PW_GRACE_NS    20000ull

typedef struct {
    uint32_t seq, blk, size, old, ftid, fret, hit;
} pw_rec;

typedef struct {
    uint32_t base;      /* guest page base */
    uint32_t refs;      /* live watch records on this page */
    uint32_t ro;        /* currently PROT_READ */
    uint32_t pend;      /* unprotect outstanding */
    uint32_t hitrec;    /* record index + 1 whose NEW line is owed */
    uint32_t faults;
} pw_page;

static pw_rec   s_pwr[PW_RECS];
static pw_page  s_pwp[PW_PAGES];
static uint32_t s_pw_npages;
static uint32_t s_pw_seq, s_pw_arms, s_pw_hits, s_pw_logged, s_pw_neigh;
static uint32_t s_pw_dis_alloc, s_pw_dis_refree, s_pw_pend_n, s_pw_wins, s_pw_winmax;
static uint32_t s_pw_allocw, s_pw_hitrep, s_pw_post;
static uint32_t s_pw_pgsize;
static uintptr_t s_pw_base;
static int      s_pw_ready;
static int      s_pw_lock;
static int      s_pw_thread;
static struct sigaction s_pw_prev_segv;
static volatile int32_t s_pw_futex;

static void pw_read_props(void);
static __thread uint32_t t_pw_blk, t_pw_idx;   /* watch-only free context */

static uint64_t pw_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int pw_on(void) {
    if (s_pw < 0) pw_read_props();
    return s_pw;
}

static void pw_lock(void) { while (__atomic_exchange_n(&s_pw_lock, 1, __ATOMIC_ACQUIRE)) ; }
static void pw_unlock(void) { __atomic_store_n(&s_pw_lock, 0, __ATOMIC_RELEASE); }

static void pw_wake(void) {
    __atomic_store_n(&s_pw_futex, 1, __ATOMIC_RELEASE);
    syscall(__NR_futex, &s_pw_futex, PW_FUTEX_WAKE, 1, NULL, NULL, 0);
}

static pw_page *pw_page_find(uint32_t base, int create) {
    uint32_t i;
    for (i = 0; i < s_pw_npages; i++)
        if (s_pwp[i].base == base) return &s_pwp[i];
    if (!create || s_pw_npages >= PW_PAGES) return NULL;
    memset(&s_pwp[s_pw_npages], 0, sizeof s_pwp[0]);
    s_pwp[s_pw_npages].base = base;
    return &s_pwp[s_pw_npages++];
}

static uint32_t pw_page_refs(uint32_t base) {
    uint32_t i, n = 0;
    for (i = 0; i < PW_RECS; i++)
        if (s_pwr[i].seq && (s_pwr[i].blk & ~(s_pw_pgsize - 1u)) == base) n++;
    return n;
}

static void pw_page_ro(pw_page *p, int ro) {
    void *a = (void *)ADDR(p->base);
    mprotect(a, s_pw_pgsize, ro ? PROT_READ : (PROT_READ | PROT_WRITE));
    __atomic_store_n(&p->ro, (uint32_t)ro, __ATOMIC_RELEASE);
}

/* The re-protect spinner: the faulting instruction retries as soon as the
 * handler returns, so a 20 us grace window has to be waited out before the page
 * is RO again. Logs the landed value for a hit (the store has retired). */
static void *pw_spinner(void *arg) {
    (void)arg;
    for (;;) {
        while (__atomic_load_n(&s_pw_pend_n, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_store_n(&s_pw_futex, 0, __ATOMIC_RELEASE);
            if (__atomic_load_n(&s_pw_pend_n, __ATOMIC_ACQUIRE) == 0u)
                syscall(__NR_futex, &s_pw_futex, PW_FUTEX_WAIT, 0, NULL, NULL, 0);
        }
        {
            uint64_t t0 = pw_ns();
            uint32_t i;
            while (pw_ns() - t0 < PW_GRACE_NS) { }
            i = (uint32_t)((pw_ns() - t0) / 1000u);
            if (i > s_pw_winmax) s_pw_winmax = i;
            s_pw_wins++;
        }
        pw_lock();
        {
            uint32_t i;
            for (i = 0; i < s_pw_npages; i++) {
                pw_page *p = &s_pwp[i];
                if (!__atomic_exchange_n(&p->pend, 0, __ATOMIC_ACQ_REL)) continue;
                if (p->hitrec) {
                    uint32_t ri = p->hitrec - 1u;
                    if (ri < PW_RECS && s_pwr[ri].seq && s_pw_logged < PW_LOG_CAP) {
                        s_pw_logged++;
                        pq_line("[pw] NEW seq=%u blk=%08X live=%08X size=%08X "
                                "free=%u tid=%u\n", s_pwr[ri].seq, s_pwr[ri].blk,
                                MEM32(s_pwr[ri].blk + PW_OFF),
                                MEM32(s_pwr[ri].blk - 4u),
                                MEM32(s_pwr[ri].blk - 4u) & 1u, ka_guest_tid());
                    }
                    p->hitrec = 0;
                }
                p->refs = pw_page_refs(p->base);
                if (p->refs && !p->ro) pw_page_ro(p, 1);
                __atomic_sub_fetch(&s_pw_pend_n, 1, __ATOMIC_ACQ_REL);
            }
        }
        pw_unlock();
    }
    return NULL;
}

/* Is the record's chunk still a standalone free chunk of the same size? Only
 * then is a store at [block+8] a post-free write; a store into an allocated
 * (or split) chunk is the engine's legal use and must not be reported. */
static int pw_still_free(uint32_t blk, uint32_t size) {
    uint32_t hs, next;
    if (!pq_readable(blk - 4u, 8u)) return 0;
    hs = MEM32(blk - 4u);
    if (!(hs & 1u) || (hs & ~3u) != size) return 0;
    next = (blk - 8u) + 4u + size;
    if (pq_readable(next, 4u) && MEM32(next) != blk - 8u) return 0;
    return 1;
}

/* SIGSEGV: a write into a page this watch made RO. Runs on the writing thread,
 * so si_addr, pc and tid are the store's own. Read-only on guest memory.
 *
 * Membership of the page table, not the `ro` flag, decides whether this is our
 * fault: a second thread can fault on the same page while the first handler is
 * still unprotecting it (ro already 0), and classifying that as a real crash
 * killed the 2026-12-08 w2 run at the Continue load. A watched block's fd/bk
 * (bytes 0..7) are the allocator's own while the chunk is free, so only a store
 * into [block+8, block+12) is a writer hit; 0..7 is counted as allocw. */
static void pw_segv(int sig, siginfo_t *si, void *uc) {
    if (s_pw == 1 && si && si->si_code == SEGV_ACCERR) {
        uintptr_t host = (uintptr_t)si->si_addr;
        uint32_t va = (uint32_t)(host - (uintptr_t)g_mem_base);
        uint32_t base = va & ~(s_pw_pgsize - 1u);
        pw_page *p = pw_page_find(base, 0);
        if (p) {
            uint32_t i, ri = PW_RECS;
            int cls = 0;              /* 0 other, 1 fd/bk, 2 hit word */
            ucontext_t *u = (ucontext_t *)uc;
            uint64_t fpc = u ? (uint64_t)u->uc_mcontext.pc : 0ull;
            uint32_t tid = ka_guest_tid();
            p->faults++;
            for (i = 0; i < PW_RECS; i++) {
                uint32_t b = s_pwr[i].blk;
                if (!s_pwr[i].seq || va < b || va >= b + 16u) continue;
                if (va >= b + PW_OFF && va < b + PW_OFF + 4u) { ri = i; cls = 2; }
                else cls = 1;
                break;
            }
            if (cls == 2 && !s_pwr[ri].hit) {
                pw_rec *r = &s_pwr[ri];
                if (!pw_still_free(r->blk, r->size)) {
                    /* Allocated or coalesced since the free: legal writes. */
                    r->hit = 2;
                    s_pw_post++;
                    if (s_pw_post <= 4u && s_pw_logged < PW_LOG_CAP) {
                        s_pw_logged++;
                        pq_line("[pw] POST seq=%u blk=%08X sz=%u addr=%u "
                                "sizew=%08X pc=%08lX offmod=%08lX func=%08X "
                                "tid=%u ftid=%u\n", r->seq, r->blk, r->size,
                                (unsigned)va, MEM32(r->blk - 4u),
                                (unsigned long)fpc,
                                (unsigned long)(s_pw_base && fpc >= s_pw_base
                                                    ? fpc - s_pw_base : 0),
                                g_cur_func, tid, r->ftid);
                    }
                } else {
                    uint32_t hs = MEM32(r->blk - 4u);
                    r->hit = 1;
                    s_pw_hits++;
                    if (s_pw_logged < PW_LOG_CAP) {
                        s_pw_logged++;
                        pq_line("[pw] HIT seq=%u blk=%08X sz=%u off=%u addr=%u "
                                "old=%08X pc=%08lX offmod=%08lX func=%08X tid=%u "
                                "ftid=%u fret=%08X free=%u sizew=%08X w0=%08X "
                                "w4=%08X w12=%08X page=%08X\n",
                                r->seq, r->blk, r->size, (unsigned)(va - r->blk),
                                (unsigned)va, MEM32(r->blk + PW_OFF),
                                (unsigned long)fpc,
                                (unsigned long)(s_pw_base && fpc >= s_pw_base
                                                    ? fpc - s_pw_base : 0),
                                g_cur_func, tid, r->ftid, r->fret, hs & 1u, hs,
                                MEM32(r->blk), MEM32(r->blk + 4u),
                                MEM32(r->blk + 12u), base);
                        p->hitrec = ri + 1u;
                    }
                }
            } else if (cls == 2) {
                s_pw_hitrep++;
            } else if (cls == 1) {
                s_pw_allocw++;
            } else {
                s_pw_neigh++;
            }
            __atomic_store_n(&p->ro, 0, __ATOMIC_RELEASE);
            if (__atomic_exchange_n(&p->pend, 1, __ATOMIC_ACQ_REL) == 0u)
                __atomic_add_fetch(&s_pw_pend_n, 1, __ATOMIC_ACQ_REL);
            mprotect((void *)ADDR(base), s_pw_pgsize, PROT_READ | PROT_WRITE);
            pw_wake();
            return;
        }
    }
    if (s_pw_prev_segv.sa_sigaction && s_pw_prev_segv.sa_sigaction != pw_segv)
        s_pw_prev_segv.sa_sigaction(sig, si, uc);
    else {
        sigaction(sig, &s_pw_prev_segv, NULL);
        raise(sig);
    }
}

static void pw_install(void) {
    struct sigaction sa, prev;
    pthread_t th;
    Dl_info di;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = pw_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &prev);
    if (prev.sa_sigaction && prev.sa_sigaction != pw_segv) s_pw_prev_segv = prev;
    s_pw_pgsize = (uint32_t)sysconf(_SC_PAGESIZE);
    if (s_pw_pgsize < 4096u || (s_pw_pgsize & (s_pw_pgsize - 1u))) s_pw_pgsize = 4096u;
    if (dladdr((void *)&pw_install, &di) && di.dli_fbase)
        s_pw_base = (uintptr_t)di.dli_fbase;
    if (!s_pw_thread) {
        if (pthread_create(&th, NULL, pw_spinner, NULL) == 0) {
            pthread_detach(th);
            s_pw_thread = 1;
        }
    }
    s_pw_ready = 1;
}

static void pw_read_props(void) {
    char v[PROP_VALUE_MAX] = {0};
    __system_property_get("debug.korra.poolwatch", v);
    s_pw = (v[0] == '1') ? 1 : 0;
    if (!s_pw_ready) pw_install();
    ka_log("[pw] state watch=%d range=%08X-%08X sizes=24,28,32,44,64 page=%u "
           "grace=%lluns recs=%u", s_pw, PW_LO, PW_HI, s_pw_pgsize,
           (unsigned long long)PW_GRACE_NS, PW_RECS);
}

/* Remove a record and, if its page has no watch left, give the page back. */
static void pw_revoke_locked(uint32_t blk, uint32_t why) {
    uint32_t i;
    for (i = 0; i < PW_RECS; i++) {
        if (s_pwr[i].seq && s_pwr[i].blk == blk) {
            uint32_t base = blk & ~(s_pw_pgsize - 1u);
            pw_page *p = pw_page_find(base, 0);
            s_pwr[i].seq = 0;
            s_pwr[i].blk = 0;
            if (why == 1u) s_pw_dis_alloc++;
            else s_pw_dis_refree++;
            if (p) {
                p->refs = pw_page_refs(base);
                if (!p->refs && p->ro) pw_page_ro(p, 0);
            }
            return;
        }
    }
}

static void pw_free_entry(uint32_t idx, uint32_t block) {
    (void)idx;
    if (!pw_on()) return;
    pw_lock();
    pw_revoke_locked(block, 2u);
    pw_unlock();
}

static void pw_alloc(uint32_t block) {
    if (s_pw != 1) return;
    pw_lock();
    pw_revoke_locked(block, 1u);
    pw_unlock();
}

static void pw_free_done(uint32_t idx, uint32_t block) {
    uint32_t hs, size, next, i, slot, base;
    pw_page *p;
    static const uint32_t sizes[5] = { 24u, 28u, 32u, 44u, 64u };
    int match = 0;
    if (!pw_on()) return;
    if (idx != 3u || block < PW_LO || block >= PW_HI) return;
    if (block & 3u || !pq_readable(block - 8u, 12u)) return;
    hs = MEM32(block - 4u);
    size = hs & ~3u;
    for (i = 0; i < 5u; i++) if (size == sizes[i]) { match = 1; break; }
    if (!match || !(hs & 1u)) return;
    if (!pq_readable(block, size)) return;
    next = (block - 8u) + 4u + size;
    /* A backward coalesce absorbs the chunk into its predecessor: the block is
     * not a standalone free chunk and its head word is allocator-owned. */
    if (pq_readable(next, 4u) && MEM32(next) != block - 8u) return;
    if (!s_pw_ready) return;

    base = block & ~(s_pw_pgsize - 1u);
    pw_lock();
    p = pw_page_find(base, 1);
    if (!p) { pw_unlock(); return; }
    /* Replace a live record on the same block (it was freed again) or the
     * oldest slot. */
    slot = PW_RECS;
    for (i = 0; i < PW_RECS; i++)
        if (s_pwr[i].blk == block) { slot = i; break; }
    if (slot == PW_RECS) {
        for (i = 0; i < PW_RECS; i++) if (!s_pwr[i].seq) { slot = i; break; }
    }
    if (slot == PW_RECS) slot = s_pw_seq % PW_RECS;
    if (s_pwr[slot].seq) {
        uint32_t obase = s_pwr[slot].blk & ~(s_pw_pgsize - 1u);
        s_pwr[slot].seq = 0;
        s_pwr[slot].blk = 0;
        if (obase != base) {
            pw_page *op = pw_page_find(obase, 0);
            if (op) {
                op->refs = pw_page_refs(obase);
                if (!op->refs && op->ro) pw_page_ro(op, 0);
            }
        }
    }
    memset(&s_pwr[slot], 0, sizeof s_pwr[slot]);
    s_pwr[slot].seq = ++s_pw_seq;
    s_pwr[slot].blk = block;
    s_pwr[slot].size = size;
    s_pwr[slot].old = MEM32(block + PW_OFF);
    s_pwr[slot].ftid = ka_guest_tid();
    s_pwr[slot].fret = pq_word(g_ebp + 4u);
    s_pw_arms++;
    p->refs = pw_page_refs(base);
    if (!p->ro && !p->pend) pw_page_ro(p, 1);
    pw_unlock();
    if (s_pw_logged < 8u) {
        s_pw_logged++;
        pq_line("[pw] arm seq=%u blk=%08X sz=%u old=%08X ftid=%u fret=%08X "
                "page=%08X refs=%u ro=%u\n", s_pwr[slot].seq, block, size,
                s_pwr[slot].old, s_pwr[slot].ftid, s_pwr[slot].fret, base,
                p->refs, p->ro);
    }
    (void)hs;
}

static void pw_stats_line(char *buf, size_t cap) {
    snprintf(buf, cap, "[pw] stats watch=%d arms=%u hits=%u hitrep=%u post=%u "
             "neigh=%u allocw=%u alloc=%u refree=%u pages=%u pend=%u "
             "wins=%u winmax_us=%u logged=%u",
             s_pw, s_pw_arms, s_pw_hits, s_pw_hitrep, s_pw_post, s_pw_neigh,
             s_pw_allocw, s_pw_dis_alloc, s_pw_dis_refree, s_pw_npages,
             s_pw_pend_n, s_pw_wins, s_pw_winmax, s_pw_logged);
}

/* Called from the free's EnterCriticalSection after the pool lock is held. */
void ka_pool_classify_locked(void) {
    pq_classify("postlock");
}

/* ---- the free hooks ----------------------------------------------------- */

/* Interior-pointer free watch (2026-12-13). A free's argument must be the start
 * of a chunk; a caller that passes a pointer INTO a chunk - a stale interior or
 * reused pointer - makes the allocator read payload bytes as a chunk header,
 * exactly the shape that puts a wild size/prev into the tree. The test is cheap
 * and read-only: the incoming block is compared arithmetically with every
 * quarantined record's still-free payload range [block, block+size); a range hit
 * is then confirmed live exactly as pq_verify_rec does (header free with the
 * recorded size, next chunk's prev == this chunk and its prev-free bit set), so
 * a split/coalesced chunk whose record has not been retired yet is not reported.
 * No guest memory is written and the free is never withheld.
 *
 * Factored out of pq_badarg so the entry correlator can report the same verdict
 * for every free, not only for the rejects; the ring is therefore walked once
 * per free and both lines share that pass. */
static pq_rec *pq_cover(uint32_t block) {
    uint32_t i;
    if (!block) return NULL;
    for (i = 0; i < PQ_RING; i++) {
        pq_rec *r = &s_ring[i];
        uint32_t hs;
        if (!r->seq || r->state != PQ_REC_FREE) continue;
        if (block <= r->block || r->size == 0u) continue;
        if ((block - r->block) >= r->size) continue;   /* not interior */
        /* The record is only "live" if its chunk is still the same free chunk:
         * the header must still say free with the recorded size, and the next
         * chunk must still point back at it and believe it free. The chain test
         * is not optional: a backward coalesce absorbs this chunk into its
         * predecessor and leaves the old header bytes untouched (still bit 0
         * set, still the old size), so a header-only test reports every later
         * free of a sub-block of that absorbed range - the first s1 soak
         * printed 1,079 such false hits (one stale seq hit at +44/+108/+172/
         * +236 of a 276 B range, i.e. 64 B objects carved out of it). */
        if (!pq_readable(r->chunk + 4u, 4u)) continue;
        hs = MEM32(r->chunk + 4u);
        if (!(hs & 1u) || (hs & ~3u) != r->size) continue;
        if (!pq_readable(r->next, 8u)) continue;
        if (pq_word(r->next) != r->chunk || !(pq_word(r->next + 4u) & 2u)) continue;
        return r;
    }
    return NULL;
}

/* Entry-side correlator (dispatch-layer capture, T1). The free's block argument
 * is host-visible at the free's own EnterCriticalSection, before the guest body
 * writes the header, and it is the value the allocator inside works on:
 * size = [block-4] & ~3 is bit-identical to sub_008297E0's read. The *caller*
 * is not visible at this layer (a lifted call pushes the DEAD0000 dummy return
 * and 0x00828D80 emits no native32/RECOMP_HOOK site), so this line carries the
 * free-event ordinal `fseq` instead, which the record pushed at LeaveCS also
 * carries: blk+tid+fseq joins the pre-body value to the post-body record.
 * `inside`/`seq` are the covering record pq_cover found; no live record covers
 * the block (the common case) and the line is not printed at all.
 *
 * Budget: only a covered free is logged. At the observed ~256 frees/s a line
 * per free spends PQ_LOG_CAP in ~0.8 s, and then the crash dump's fseq= has no
 * matching ENTRY line - the join would be decorative exactly when the fault is
 * judged. The covered free *is* the case the hunt needs (it is the same event a
 * BADARG names, with the pre-body header size and the ordinal added).
 *
 * `gen=` caveat: it is pq_gen_str's OFFSET-side verdict, evaluated here before
 * the guest body runs and for the *cover* record's block, not for this free's
 * block. So `gen=live-alloc(...)` means the alloc map still holds the cover
 * record's block (header and map disagree); it is NOT evidence that this free's
 * block was reallocated, and it is not a mutation verdict.
 *
 * Read-only; the only guest read is MEM32(block-4), behind pq_readable. */
static void pq_entry_free(uint32_t idx, uint32_t block, uint32_t fseq,
                          pq_rec *cov) {
    uint32_t size = 0u;
    char gs[96];
    pq_bump(&s_entry_seen);
    if (!cov) return;
    if (pq_readable(block - 4u, 4u)) size = MEM32(block - 4u) & ~3u;
    pq_gen_str(cov, gs, sizeof gs);
    if (s_entry_logged < PQ_LOG_CAP) {
        s_entry_logged++;
        pq_line("[poolq] ENTRY free blk=%08X idx=%u size=%u fseq=%u "
                "inside=%08X/seq=%u gen=%s tid=%u\n",
                block, idx, size, fseq, cov ? cov->block : 0u,
                cov ? cov->seq : 0u, gs, ka_guest_tid());
    }
}

/* One [poolq] BADARG line per new tuple, capped by the shared log budget; the
 * counters are uncapped, so a clean run still states hits over checks. `cov` is
 * the live covering record pq_cover already found for this free. */
static void pq_badarg(uint32_t block, pq_rec *cov) {
    pq_rec *r = cov;
    pq_bump(&s_badarg_checks);
    if (!r) return;
    if (block == s_badarg_blk && r->block == s_badarg_in &&
        r->seq == s_badarg_seq) return;                /* already reported */
    s_badarg_blk = block;
    s_badarg_in = r->block;
    s_badarg_seq = r->seq;
    pq_bump(&s_badarg_hits);
    if (s_logged < PQ_LOG_CAP) {
        uint32_t from[4];
        char fb[64];
        int nf = pq_from_chain(g_ebp, from, 4), fl = 0, k;
        /* chain = the two frames above the free's own caller (from[0] is
         * [ebp+4], printed separately as caller=). */
        for (k = 1; k < nf && k <= 2 && fl < (int)sizeof fb - 9; k++)
            fl += snprintf(fb + (size_t)fl, sizeof fb - (size_t)fl,
                           "%s%08X", k > 1 ? "," : "", from[k]);
        fb[fl] = 0;
        s_logged++;
        pq_line("[poolq] BADARG free block=%08X inside=%08X sz=%u seq=%u "
                "caller=%08X chain=%s tid=%u\n",
                block, r->block, r->size, r->seq, pq_word(g_ebp + 4u),
                nf > 1 ? fb : "-", ka_guest_tid());
    }
}

/* Called at the free's own EnterCriticalSection, before the pool lock. */
void ka_pool_q_free_entry(uint32_t idx, uint32_t block) {
    pq_ctx c;
    uint32_t hs, hp, fseq;
    pq_rec *cov = NULL;
    int qon = pq_on(), con = pq_cls(), wild = pq_wild(), won = pw_on();
    if (!qon && !con && !wild && !won) return;
    /* Free-event ordinal, taken before the guest body runs: this is what joins
     * the ENTRY line below to the record the same free pushes at its LeaveCS,
     * with no caller identity (none is available at this layer - T1). */
    fseq = qon ? ++s_fe : 0u;
    if (qon) {
        /* Interior-pointer test first: it needs no guest header read, only the
         * quarantined ranges, and it names a bad free argument before any other
         * instrument consumes the event. The covering record it finds is handed
         * to the ENTRY line too, so the ring is walked once per free. */
        cov = pq_cover(block);
        pq_badarg(block, cov);
        pq_entry_free(idx, block, fseq, cov);
    }
    if (won) {
        t_pw_idx = idx;
        t_pw_blk = block;
        pw_free_entry(idx, block);
    }
    if (!qon && !con && !wild) return;
    if (!pq_readable(block - 8u, 12u)) {
        /* The header itself is not range-readable. The wild watch still
         * names the caller; the ring/classifier have nothing to hash. */
        if (wild && block != 0u && s_logged < PQ_LOG_CAP) {
            uint32_t a0 = pq_word(g_ebp + 8u), a1 = pq_word(g_ebp + 0xCu);
            uint32_t from[8];
            char fb[96];
            int fl = 0, k, nfrom = pq_from_chain(g_ebp, from, 8);
            for (k = 0; k < nfrom && fl < (int)sizeof fb - 9; k++)
                fl += snprintf(fb + (size_t)fl, sizeof fb - (size_t)fl,
                               "%s%08X", k ? "," : "", from[k]);
            fb[fl] = 0;
            s_logged++;
            s_wild_checks++;
            s_wild_hits++;
            pq_line("[poolwild] unreadable blk=%08X idx=%u caller=%08X from=%s "
                    "tid=%u a0=%08X a1=%08X\n",
                    block, idx, pq_word(g_ebp + 4u), nfrom ? fb : "-",
                    ka_guest_tid(), a0, a1);
        }
        return;
    }

    memset(&c, 0, sizeof c);
    c.active = 1;
    hp = MEM32(block - 8u);
    hs = MEM32(block - 4u);
    c.idx = idx;
    c.block = block;
    c.chunk = block - 8u;
    c.h_prev = hp;
    c.h_size = hs;
    c.ftid = ka_guest_tid();
    c.fseq = fseq;
    c.fret = pq_word(g_ebp + 4u);
    c.fsp = g_esp;
    /* Free-time ebp-chain attempt for the OFFSET line. Lifted calls push the
     * DEAD0000 dummy return, so this is usually empty - recorded anyway so
     * the first non-empty chain is evidence, not a new probe. */
    c.nffrom = pq_from_chain(g_ebp, c.ffrom, 4);

    s_frees++;
    if (idx < PQ_POOL_MAX) s_pool_n[idx]++;
    if (hs & 2u) {
        s_bit1++;
        if (!hp) s_bit1_prev0++;
        if (!pq_plausible_prev(block, hp)) s_bit1_bad++;
    } else if (!hp) {
        /* Normal and frequent on Windows (845/8393): a live predecessor whose
         * last payload word happens to be 0. Kept as the live-tail baseline. */
        s_live_tail++;
    }

    if (pq_readable(PQ_POOL_ARR, 4u)) {
        uint32_t pool = MEM32(PQ_POOL_ARR) + idx * PQ_POOL_STRIDE;
        c.pool = pool;
        if (pq_readable(pool, 0x44u)) {
            c.region = MEM32(pool + 0x38u);
        }
    }

    if (qon) {
        c.have_alloc = pq_amap_take(block, &c);
        /* Double-free: the same block is still on the ring and still a free
         * chunk. If the chunk is live again (bit 0 clear), the allocation hook
         * simply missed the reuse; that is not a double free. */
        uint32_t i;
        for (i = 0; i < PQ_RING; i++) {
            pq_rec *r = &s_ring[i];
            if (r->seq && r->state == PQ_REC_FREE && r->block == block) {
                if (!(hs & 1u)) {
                    r->state = PQ_REC_REUSED;
                    s_qreuse++;
                    /* Reuse generation: the block is live at its second free,
                     * so it was allocated after the recorded free even if the
                     * alloc hook never saw that allocation. `raseq` is the map
                     * epoch the free just retired (0 = a further map miss), and
                     * the tail line reports it on this REUSED record. */
                    pq_bump(&r->regen);
                    pq_bump(&s_qgen);
                    r->raseq = c.aseq;
                    r->ratid = c.atid;
                    r->raret = c.aret;
                } else {
                    s_double++;
                    if (s_logged < PQ_LOG_CAP) {
                        s_logged++;
                        pq_line("[poolq] DOUBLE blk=%08X sz=%u pool=%08X "
                                "prev=%08X size=%08X first(tid=%u fseq=%u "
                                "seq=%u stack=%08X/%08X/%08X) second(tid=%u "
                                "fseq=%u stack=%08X/%08X/%08X)\n",
                                block, r->size, r->pool, hp, hs, r->ftid,
                                r->fseq, r->seq, pq_word(r->fsp),
                                pq_word(r->fsp + 4u), pq_word(r->fsp + 8u),
                                c.ftid, c.fseq, pq_word(c.fsp),
                                pq_word(c.fsp + 4u), pq_word(c.fsp + 8u));
                    }
                }
                break;
            }
        }
    }

    t_ctx = c;
    if (wild) pq_wild_check(&c, hp, hs);
    if (qon && (s_frees % PQ_STAT_EVERY) == 0u) pq_stats();
    else if ((wild || won) && !qon && (s_frees % PQ_STAT_EVERY) == 0u) pq_stats();
}

/* Called at the free's own LeaveCriticalSection: the free has completed and
 * the pool lock is still held, so the checksum sees the free's own header
 * writes (fd/bk, next->prev, next->bit1) and no concurrent free. */
void ka_pool_q_free_done(void) {
    pq_ctx c;
    pq_rec r;
    uint32_t hs, size, next;
    if (!t_ctx.active) {
        if (t_pw_blk) { pw_free_done(t_pw_idx, t_pw_blk); t_pw_blk = 0; }
        return;
    }
    c = t_ctx;
    t_ctx.active = 0;
    t_pw_blk = 0;
    pw_free_done(c.idx, c.block);
    if (!pq_on()) return;
    if (!pq_readable(c.block - 8u, 12u)) return;

    hs = MEM32(c.block - 4u);
    size = hs & ~3u;
    if (!size || size > 0x10000000u) return;
    if (size < 0xCu || !pq_readable(c.block, size)) return;
    next = c.chunk + 4u + size;

    memset(&r, 0, sizeof r);
    r.seq = ++s_seq;
    r.fseq = c.fseq;
    r.state = PQ_REC_FREE;
    r.idx = c.idx;
    r.pool = c.pool;
    r.block = c.block;
    r.chunk = c.chunk;
    r.size = size;
    r.hsize = hs;
    r.next = next;
    r.nprev = pq_word(next);
    r.nsize = pq_word(next + 4u);
    r.ftid = c.ftid;
    r.fret = c.fret;
    r.fsp = c.fsp;
    r.atid = c.atid;
    r.aret = c.aret;
    r.asp = c.asp;
    r.aseq = c.aseq;
    r.sum = pq_sum(c.block, size);
    r.tail[0] = pq_word(c.block + size - 4u);
    r.tail[1] = pq_word(c.block + size - 8u);
    r.tail[2] = pq_word(c.block + size - 12u);
    r.tail[3] = pq_word(c.block + size - 16u);
    /* Offset-naming window: per-16 B segment checksums from payload offset 8,
     * plus a full word shadow for small payloads. Same readability guard as
     * the whole sum above, so every segment below is safe to hash. */
    {
        uint32_t cov = size - 8u, i, nw;
        if (cov > PQ_SEG_COV) { cov = PQ_SEG_COV; r.trunc = 1; }
        r.nseg = (uint16_t)((cov + 15u) / 16u);
        if (r.nseg > PQ_SEG) r.nseg = PQ_SEG;
        for (i = 0; i < r.nseg; i++) r.segsum[i] = pq_seg_hash(c.block, i);
        s_segrec++;
        if (r.trunc) s_segtrunc++;
        nw = (size - 8u) / 4u;
        if (nw > 0u && nw <= PQ_SHW) {
            for (i = 0; i < nw; i++)
                r.shadow[i] = MEM32(c.block + 8u + i * 4u);
            r.nshad = (uint8_t)nw;
            s_segshad++;
        }
    }
    r.nffrom = (uint8_t)(c.nffrom > 4 ? 4 : c.nffrom);
    {
        uint32_t fi;
        for (fi = 0; fi < r.nffrom; fi++) r.ffrom[fi] = c.ffrom[fi];
    }
    /* A backward coalesce absorbs this chunk into its predecessor: the block
     * is no longer the head of a free chunk, so a later checksum over it would
     * compare allocator-owned data. The predecessor's own record covers the
     * interesting window. */
    if (r.nprev != r.chunk) {
        s_merged++;
        return;
    }
    s_rec++;
    pq_ring_push(&r);
}

/* Entry-side alloc correlator: the mirror of pq_entry_free on the allocator's
 * LeaveCS, where the block is live in EDI and the pool index is the same frame
 * slot the free hook reads ([ebp+8]). `fseq` is the free-event ordinal of the
 * record this block retires (0 = no quarantined record covers it), so a
 * captured free/alloc pair prints the same fseq on both sides. Read-only, own
 * log budget, MEM32 only behind pq_readable. */
static void pq_entry_alloc(uint32_t idx, uint32_t block, uint32_t fseq) {
    uint32_t size = 0u;
    pq_bump(&s_aent_seen);
    if (pq_readable(block - 4u, 4u)) size = MEM32(block - 4u) & ~3u;
    if (s_aent_logged < PQ_LOG_CAP) {
        s_aent_logged++;
        pq_line("[poolq] ENTRY alloc blk=%08X idx=%u size=%u fseq=%u "
                "tid=%u\n", block, idx, size, fseq, ka_guest_tid());
    }
}

/* Shared allocation bookkeeping for BOTH pool allocators. The primary allocator
 * (sub_00829000) and the second one (sub_00828FA0) each return a chunk in EDI at
 * their own LeaveCS, so both must record the block in the alloc map and retire
 * the quarantine record it takes: a block that enters the heap through the
 * second allocator and is later freed through sub_00828D80 otherwise records
 * atid=0/aseq=0 and answers `gen=unknown(map-miss)` at judgement - the same
 * shape as a genuinely missed hook, i.e. a blind spot in the reuse generation
 * (and possibly part of the known ~5.5 % map-miss rate). `idx` is the pool index
 * from [ebp+8] (0 when that slot is not readable).
 *
 * Read-only w.r.t. the guest, but not consequence-free: the map insert is host
 * memory, every MEM32 sits behind pq_readable, and a wild value can only (a)
 * insert a dead map key, or (b) when it happens to equal a block still on the
 * ring, retire that record as REUSED early and so suppress the eviction
 * verification it would otherwise have got - the same exposure the primary hook
 * has always had, not a new one. The map is shared by both sites, so this also
 * spends hash slots; a miss stays visible as atid=0/aent= on the counters. The
 * insert itself is idempotent (same key refreshes the entry), so a path that
 * somehow reached both sites would double only the accounting lines. */
static void pq_alloc_common(uint32_t idx, uint32_t block) {
    pq_rec *hit = NULL;
    uint32_t i, aep;
    if (!pq_readable(block - 8u, 12u)) {
        pq_entry_alloc(idx, block, 0u);
        return;
    }
    aep = pq_amap_put(block);
    /* Reuse generation: this is the only place the *site* of the allocation
     * that takes a quarantined block is still known (tid, [ebp+4], ret), so it
     * is stored on the record - including a record already retired as REUSED,
     * because that is the record whose tail line reports the reuse. Newest
     * first, stopping at the first match or the first empty slot: records are
     * pushed in slot order, so a block freed recently is a few slots away and
     * the walk never exceeds the old full scan. Same non-atomic ring read the
     * old loop did (another pool's free_done can replace a slot under its own
     * lock); the stop-at-first-match keeps that window as narrow as it was. */
    for (i = 1; i <= PQ_RING; i++) {
        pq_rec *r = &s_ring[(s_pos - i) % PQ_RING];
        if (!r->seq) break;
        if (r->block == block) { hit = r; break; }
    }
    if (!hit) { pq_entry_alloc(idx, block, 0u); return; }
    pq_entry_alloc(idx, block, hit->fseq);
    if (hit->state == PQ_REC_FREE) {
        hit->state = PQ_REC_REUSED;
        hit->atid = ka_guest_tid();
        hit->aret = pq_word(g_ebp + 4u);
        s_qreuse++;
        pq_bump(&s_qgen);
    }
    pq_bump(&hit->regen);
    hit->raseq = aep;          /* epoch this put got, 0 = no slot */
    hit->ratid = ka_guest_tid();
    hit->raret = pq_word(g_ebp + 4u);
}

/* Called at the primary allocator's LeaveCriticalSection (sub_00829000, block
 * in EDI): record the allocation call site and retire a matching quarantine
 * record. pw_alloc stays first and outside the property gate: the [pw] page
 * watch baseline is not part of this instrument. */
void ka_pool_q_alloc(uint32_t block) {
    uint32_t idx = 0u;
    pw_alloc(block);
    if (!pq_on()) return;
    /* The allocator's own (pool index, block) pair is host-visible here too, so
     * the alloc side can be printed and joined to the record it retires. */
    if (pq_readable(g_ebp + 8u, 4u)) idx = MEM32(g_ebp + 8u);
    pq_alloc_common(idx, block);
}

/* The SECOND pool allocator (sub_00828FA0), not the pool free's third caller.
 * Verified from the lifted body (recomp_0054.c:91679-91764, verifier2 + sitefa):
 * it takes arg0 as a pool index against 0xCA1EF0 stride 0x48, EnterCS on
 * pool+0x20, pushes (size, class, [pool+0x38]) into sub_00829980 - the same bin
 * helper the primary allocator calls at 91817 - adds size+4 to [pool+0x40], and
 * returns the block in eax; it never calls sub_00828D80. So its allocations are
 * real pool blocks and must feed the same map/ring/ENTRY path
 * (pq_alloc_common); the earlier "log-only, role unconfirmed" branch left every
 * such block without a map entry, which the free side then reported as a map
 * miss.
 *
 * The block at this LeaveCS is that returned chunk - 0 when the helper failed,
 * in which case this stops after its own SITE_FA line. The SITE_FA line is this
 * site's denominator (s_fa_seen/logged, every sighting) and is printed
 * immediately before this allocation's shared [poolq] ENTRY alloc line. No
 * pw_alloc here: the [pw] baseline belongs to the primary allocator only.
 * Default off
 * (debug.korra.poolq=1); declared at its single call site because
 * host_android.h is comment-only in this commit (same shape as the reject
 * accessors above). */
void ka_pool_q_alloc_fa(uint32_t block) {
    uint32_t idx = 0u, size = 0u;
    if (!pq_on()) return;
    pq_bump(&s_fa_seen);
    if (pq_readable(g_ebp + 8u, 4u)) idx = MEM32(g_ebp + 8u);
    if (pq_readable(block - 4u, 4u)) size = MEM32(block - 4u) & ~3u;
    if (s_fa_logged < PQ_LOG_CAP) {
        s_fa_logged++;
        pq_line("[poolq] SITE_FA blk=%08X idx=%u size=%u tid=%u\n",
                block, idx, size, ka_guest_tid());
    }
    /* A helper failure returns 0 in EAX (and EDI follows it), so this site can
     * reach its LeaveCS with block == 0. No chunk was handed out, so a zero must
     * not produce an ENTRY alloc line, a map key or an aent= count: aent=/fa=
     * are read as hand-out denominators, and fa= already recorded this sighting
     * as one SITE_FA line with blk=00000000. The primary allocator has the same
     * shape - `edi = eax` at recomp_0054.c:91835 (0x0082904C), test/je to the
     * shared tail 0x00829061 whose LeaveCS import call is at :91861 with EDI
     * still the chunk or 0 - but its zero path is deliberately left alone:
     * aent= has been reported since e26e5e8, and silently dropping entries from
     * a series T3 may already quote would rewrite what earlier logs mean. That
     * zero case is harmless and visible (readability fails, one ENTRY alloc
     * blk=00000000, no map key), so the two sites differ on purpose. */
    if (!block) return;
    pq_alloc_common(idx, block);
}

/* ---- crash dump --------------------------------------------------------- */

/* Synchronous, raw-fd dump from the crash handler: counters, then every ring
 * record that is still a free chunk of the same size. The verification is the
 * same one eviction uses, so the fault's own predecessor is judged even if it
 * was recorded seconds earlier. */
void ka_pool_q_dump(const char *why) {
    uint32_t i, n;
    char xb[24];
    if (!pq_on() && !pq_cls() && !pq_wild() && s_pw != 1) return;
    /* The faulting thread still owns its free record; classify at the crash
     * state too, even if the post-lock pass already ran. */
    if (pq_cls() && t_ctx.active) pq_classify(why ? why : "crash");
    /* Same gate as pq_stats: this line also prints for a run that armed only
     * the classifier/wild watch/page watch, and rgen only counts under poolq. */
    xb[0] = 0;
    if (pq_on()) snprintf(xb, sizeof xb, " rgen=%u", s_qgen);
    pq_line("[poolq] dump %s frees=%u bit1=%u bit1_prev0=%u bit1_bad=%u "
            "live_tail=%u rec=%u merged=%u reuse=%u stale=%u ver_ok=%u "
            "ver_bad=%u double=%u ring=%u seq=%u class=%u(a=%u b=%u b3=%u "
            "b4=%u other=%u) wild=%u/%u(chk/hit) seg=%u(shad=%u trunc=%u "
            "loc=%u word=%u beyond=%u clean=%u badarg=%u/%u(hit/chk) "
            "entry=%u/%u aent=%u/%u fa=%u/%u(log/seen)%s)\n",
            why ? why : "?", s_frees, s_bit1, s_bit1_prev0, s_bit1_bad,
            s_live_tail, s_rec, s_merged, s_qreuse, s_qstale, s_qok, s_qbad,
            s_double, s_count, s_seq, s_cls_runs, s_cls_a, s_cls_b, s_cls_b3,
            s_cls_b4, s_cls_other, s_wild_checks, s_wild_hits,
            s_segrec, s_segshad, s_segtrunc, s_segloc, s_segword,
            s_segbeyond, s_segclean, s_badarg_hits, s_badarg_checks,
            s_entry_logged, s_entry_seen, s_aent_logged, s_aent_seen,
            s_fa_logged, s_fa_seen, xb);
    {
        char line[400];
        int len = snprintf(line, sizeof line, "[poolq] per-pool frees:");
        uint32_t k;
        for (k = 0; k < PQ_POOL_MAX && len > 0 && len < (int)sizeof line - 16; k++) {
            if (s_pool_n[k])
                len += snprintf(line + len, sizeof line - (size_t)len, " %u:%u",
                                k, s_pool_n[k]);
        }
        if (len > 0) {
            line[len++] = '\n';
            {
                ssize_t w = write(2, line, (size_t)len);
                (void)w;
            }
        }
    }
    n = s_count < PQ_RING ? s_count : PQ_RING;
    for (i = 0; i < n; i++) {
        pq_rec *r = &s_ring[(s_pos - n + i) % PQ_RING];
        if (!r->seq || r->state != PQ_REC_FREE) continue;
        (void)pq_verify_rec(r, why);
    }
    /* The last records, victim or not: the free order around the fault names
     * the chunk's neighbours even when the checksum matched. `aseq`/`regen`
     * are the record's own generation: regen>0 means the block was allocated
     * again after this free (the record is then REUSED), and ra= is that
     * allocation's map epoch/tid/ret; regen=0 with aseq=0 is the map miss a
     * catch line reports as unknown. */
    n = s_count < 24u ? s_count : 24u;
    for (i = 0; i < n; i++) {
        pq_rec *r = &s_ring[(s_pos - n + i) % PQ_RING];
        if (!r->seq) continue;
        pq_line("[poolq] tail #%u blk=%08X sz=%u hdr=%08X st=%u next=%08X "
                "nprev=%08X ftid=%u fret=%08X atid=%u aseq=%u regen=%u "
                "ra=%u/%u/%08X seq=%u fseq=%u\n",
                (s_seq - r->seq) + 1u, r->block, r->size, r->hsize, r->state,
                r->next, r->nprev, r->ftid, r->fret, r->atid, r->aseq,
                r->regen, r->raseq, r->ratid, r->raret, r->seq, r->fseq);
    }
    if (s_pw == 1) {
        char pwbuf[256];
        pw_stats_line(pwbuf, sizeof pwbuf);
        pq_line("%s\n", pwbuf);
    }
}
