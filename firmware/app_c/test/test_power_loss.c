/* Power-loss sweeps for the C slot-state writer (cerberus_nv.c).
 *
 * Fault model (same as firmware/bl2_rust/tests/power_loss.rs), per byte
 * operation, with one byte "in flight" when the power dies:
 *   TEAR_CLEAN: the in-flight byte is left untouched.
 *   TEAR_TORN:  program: each bit the program would clear either made it or
 *               did not (per-bit random subset; bits are only ever cleared).
 *               erase: the byte is left in an arbitrary state.
 * After the cut every flash operation fails until the power is back.
 * Randomness is a fixed-seed xorshift, so every failure reproduces.
 *
 * Checks:
 *   1. one commit, cut at every byte operation, at the production sector size
 *      (4096) and at 64 bytes; survivor must be the old or the new record;
 *   2. a whole OTA lifecycle (begin_update .. confirm, twice, with a stand-in
 *      for BL2's Pending->Testing step), a cut at every byte operation, then
 *      a SECOND cut at every byte operation of a commit made on top of
 *      whatever the first cut left behind.
 *   After every cut the state must also be usable: a fault-free commit works.
 *
 *   test_power_loss
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cerberus_flash.h"
#include "cerberus_nv.h"

#define MAX_SECTOR 4096u
#define LOG_MAX    32u

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond, name)                                              \
    do {                                                               \
        g_checks++;                                                    \
        if (cond) {                                                    \
            (void)printf("  [ok]   %s\n", (name));                     \
        } else {                                                       \
            g_failures++;                                              \
            (void)printf("  [FAIL] %s (line %d)\n", (name), __LINE__); \
        }                                                              \
    } while (0)

static void note_failure(const char *what, uint32_t variant, int64_t cut, int64_t cut2)
{
    g_failures++;
    if (g_failures <= 20) {
        (void)printf("  [FAIL] %s (variant %u, cut %lld, second cut %lld)\n", what,
                     (unsigned)variant, (long long)cut, (long long)cut2);
    }
}

/* ---- fault-injecting NOR flash ---------------------------------------------- */

typedef enum {
    TEAR_CLEAN = 0,
    TEAR_TORN = 1
} tear_t;

typedef struct {
    tear_t tear;
    uint64_t seed;
} variant_t;

static const variant_t VARIANTS[4] = {
    { TEAR_CLEAN, 0u }, { TEAR_TORN, 1u }, { TEAR_TORN, 2u }, { TEAR_TORN, 3u }
};

typedef struct {
    uint32_t sector;
    uint32_t ops;      /* byte operations completed since power-on */
    bool armed;
    bool dead;
    uint32_t cut_at;   /* the power dies when ops reaches this value */
    tear_t tear;
    uint64_t rng;
    uint32_t log_n;    /* every fully programmed valid record: ops after the write, record */
    uint32_t log_end[LOG_MAX];
    nv_state_t log_st[LOG_MAX];
    uint8_t mem[2u * MAX_SECTOR]; /* must stay last: fcopy copies only the used part */
} fflash_t;

static fflash_t g_base; /* reference runs and the flash that is carried forward */
static fflash_t g_c1;   /* after the first cut */
static fflash_t g_c2;   /* after the second cut */
static fflash_t g_tmp;  /* scratch for survivor_of / usable */
static fflash_t g_rec;  /* scratch for reference recovery runs */

static void finit(fflash_t *f, uint32_t sector)
{
    f->sector = sector;
    (void)memset(f->mem, 0xFF, 2u * sector);
    f->ops = 0u;
    f->armed = false;
    f->dead = false;
    f->cut_at = 0u;
    f->tear = TEAR_CLEAN;
    f->rng = 1u;
    f->log_n = 0u;
}

static void fcopy(fflash_t *dst, const fflash_t *src)
{
    (void)memcpy(dst, src, offsetof(fflash_t, mem) + (2u * src->sector));
}

/* power is (back) on, no cut scheduled */
static void fpower_on(fflash_t *f)
{
    f->ops = 0u;
    f->armed = false;
    f->dead = false;
    f->log_n = 0u;
}

/* power is on and dies when the cut_at-th byte operation starts */
static void farm(fflash_t *f, uint32_t cut_at, tear_t tear, uint64_t seed)
{
    fpower_on(f);
    f->armed = true;
    f->cut_at = cut_at;
    f->tear = tear;
    f->rng = (seed * 0x9E3779B97F4A7C15u) | 1u;
}

static uint8_t next_rand(fflash_t *f)
{
    uint64_t x = f->rng;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    f->rng = x;
    return (uint8_t)(x >> 24);
}

/* one byte operation: erase the byte, or program it with val */
static int32_t fstep(fflash_t *f, uint32_t idx, uint8_t val, bool erase)
{
    if (f->dead) {
        return FLASH_ERR_DEVICE;
    }
    if (f->armed && (f->cut_at == f->ops)) {
        f->dead = true;
        if (f->tear == TEAR_TORN) {
            uint8_t old = f->mem[idx];
            uint8_t r = next_rand(f);

            if (erase) {
                f->mem[idx] = r;
            } else {
                uint8_t diff = (uint8_t)(old & (uint8_t)~val); /* bits the program would clear */

                f->mem[idx] = (uint8_t)(old ^ (uint8_t)(diff & r));
            }
        }
        return FLASH_ERR_DEVICE;
    }
    f->ops++;
    f->mem[idx] = erase ? 0xFFu : (uint8_t)(f->mem[idx] & val);
    return FLASH_OK;
}

static bool in_range(const fflash_t *f, uint32_t addr, uint32_t len)
{
    uint32_t size = 2u * f->sector;

    return (addr >= NV_BASE_ADDR) && (len <= size) && ((addr - NV_BASE_ADDR) <= (size - len));
}

static void flog(fflash_t *f, const nv_state_t *st)
{
    if (f->log_n >= LOG_MAX) {
        (void)fprintf(stderr, "record log overflow\n");
        exit(2);
    }
    f->log_end[f->log_n] = f->ops;
    f->log_st[f->log_n] = *st;
    f->log_n++;
}

static int32_t f_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    const fflash_t *f = (const fflash_t *)ctx;
    uint32_t i;

    if (!in_range(f, addr, len)) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < len; i++) {
        buf[i] = f->mem[(addr - NV_BASE_ADDR) + i];
    }
    return FLASH_OK;
}

static int32_t f_erase(void *ctx, uint32_t addr)
{
    fflash_t *f = (fflash_t *)ctx;
    uint32_t off;
    uint32_t i;

    if (!in_range(f, addr, f->sector) || (((addr - NV_BASE_ADDR) % f->sector) != 0u)) {
        return FLASH_ERR_RANGE;
    }
    off = addr - NV_BASE_ADDR;
    for (i = 0u; i < f->sector; i++) {
        if (fstep(f, off + i, 0xFFu, true) != FLASH_OK) {
            return FLASH_ERR_DEVICE;
        }
    }
    return FLASH_OK;
}

static int32_t f_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    fflash_t *f = (fflash_t *)ctx;
    uint32_t off;
    uint32_t i;

    if (!in_range(f, addr, len)) {
        return FLASH_ERR_RANGE;
    }
    off = addr - NV_BASE_ADDR;
    for (i = 0u; i < len; i++) {
        if (fstep(f, off + i, data[i], false) != FLASH_OK) {
            return FLASH_ERR_DEVICE;
        }
    }
    if (len == NV_RECORD_SIZE) {
        nv_state_t st;

        if (nv_decode(data, &st)) {
            flog(f, &st);
        }
    }
    return FLASH_OK;
}

static void fmake_hal(fflash_t *f, cerberus_flash_t *hal)
{
    hal->ctx = f;
    hal->sector_size = f->sector;
    hal->read = f_read;
    hal->erase_sector = f_erase;
    hal->write = f_write;
}

static uint64_t mix(uint64_t seed, uint32_t c)
{
    return (seed * 1000003u) + (uint64_t)c;
}

/* ---- survivors and invariants ------------------------------------------------- */

typedef struct {
    bool have; /* false: no valid record, the factory state is used */
    nv_state_t st;
} surv_t;

typedef struct {
    uint32_t n;
    uint32_t end[LOG_MAX];
    nv_state_t st[LOG_MAX];
} ref_t;

static bool same_state(const nv_state_t *a, const nv_state_t *b)
{
    return (a->seq == b->seq) && (a->active == b->active) && (a->status[0] == b->status[0])
           && (a->status[1] == b->status[1]) && (a->trials_left == b->trials_left);
}

static bool surv_eq(const surv_t *a, const surv_t *b)
{
    if (a->have != b->have) {
        return false;
    }
    return !a->have || same_state(&a->st, &b->st);
}

static void take_ref(const fflash_t *f, ref_t *r)
{
    uint32_t i;

    r->n = f->log_n;
    for (i = 0u; i < f->log_n; i++) {
        r->end[i] = f->log_end[i];
        r->st[i] = f->log_st[i];
    }
}

/* the record a reboot would see */
static surv_t survivor_of(const fflash_t *f)
{
    cerberus_flash_t hal;
    surv_t s;

    fcopy(&g_tmp, f);
    fpower_on(&g_tmp);
    fmake_hal(&g_tmp, &hal);
    s.have = false;
    s.st = nv_factory_state();
    if (nv_load(&hal, NV_BASE_ADDR, &s.st, &s.have) != NV_OK) {
        note_failure("nv_load failed after a power cut", 0u, -1, -1);
    }
    return s;
}

/* after = the last commit that finished before the cut, or the one in flight
 * (which can land completely if the cut hits its very last bit). */
static bool survivor_ok(const surv_t *prev, const ref_t *ref, uint32_t cut, const surv_t *after)
{
    uint32_t done = 0u;
    surv_t last_done = *prev;

    while ((done < ref->n) && (ref->end[done] <= cut)) {
        done++;
    }
    if (done > 0u) {
        last_done.have = true;
        last_done.st = ref->st[done - 1u];
    }
    if (surv_eq(after, &last_done)) {
        return true;
    }
    if (done < ref->n) {
        surv_t in_flight;

        in_flight.have = true;
        in_flight.st = ref->st[done];
        return surv_eq(after, &in_flight);
    }
    return false;
}

/* power is back: a fault-free commit must work and be read back exactly */
static bool usable(const fflash_t *f)
{
    cerberus_flash_t hal;
    nv_state_t st;
    nv_state_t back;
    bool found = false;
    bool found2 = false;
    uint32_t expect;

    fcopy(&g_tmp, f);
    fpower_on(&g_tmp);
    fmake_hal(&g_tmp, &hal);
    if (nv_load(&hal, NV_BASE_ADDR, &st, &found) != NV_OK) {
        return false;
    }
    expect = found ? (st.seq + 1u) : 1u;
    if (nv_commit(&hal, NV_BASE_ADDR, &st) != NV_OK) {
        return false;
    }
    if (st.seq != expect) {
        return false;
    }
    if (nv_load(&hal, NV_BASE_ADDR, &back, &found2) != NV_OK) {
        return false;
    }
    return found2 && same_state(&back, &st);
}

/* ---- the sequences under test --------------------------------------------------- */

/* stand-in for BL2's Pending -> Testing transition (select_boot, step 2) */
static int32_t fake_bl2_trial(const cerberus_flash_t *h, nv_slot_t slot)
{
    nv_state_t st;
    bool found = false;
    int32_t rc = nv_load(h, NV_BASE_ADDR, &st, &found);

    if (rc != NV_OK) {
        return rc;
    }
    st.status[nv_slot_index(slot)] = NV_STATUS_TESTING;
    st.trials_left = 2u;
    return nv_commit(h, NV_BASE_ADDR, &st);
}

/* A full OTA lifecycle, twice (A -> B, then B -> A): 8 commits. It stops at
 * the first error, which is how a power cut shows up. */
static bool lifecycle(const cerberus_flash_t *h)
{
    return (nv_begin_update(h, NV_BASE_ADDR, NV_SLOT_B) == NV_OK)
           && (nv_mark_pending(h, NV_BASE_ADDR, NV_SLOT_B) == NV_OK)
           && (fake_bl2_trial(h, NV_SLOT_B) == NV_OK)
           && (nv_confirm(h, NV_BASE_ADDR, NV_SLOT_B) == NV_OK)
           && (nv_begin_update(h, NV_BASE_ADDR, NV_SLOT_A) == NV_OK)
           && (nv_mark_pending(h, NV_BASE_ADDR, NV_SLOT_A) == NV_OK)
           && (fake_bl2_trial(h, NV_SLOT_A) == NV_OK)
           && (nv_confirm(h, NV_BASE_ADDR, NV_SLOT_A) == NV_OK);
}

/* a commit on top of whatever the first power cut left behind */
static int32_t recovery_commit(const cerberus_flash_t *h)
{
    nv_state_t st;
    bool found = false;
    int32_t rc = nv_load(h, NV_BASE_ADDR, &st, &found);

    if (rc != NV_OK) {
        return rc;
    }
    return nv_commit(h, NV_BASE_ADDR, &st);
}

/* ---- sweeps ------------------------------------------------------------------------ */

static void sweep_single_commit(uint32_t sector, uint32_t nvar, bool check_usable)
{
    cerberus_flash_t bhal;
    cerberus_flash_t chal;
    nv_state_t last = nv_factory_state();
    uint32_t round;

    finit(&g_base, sector);
    fmake_hal(&g_base, &bhal);
    if (nv_commit(&bhal, NV_BASE_ADDR, &last) != NV_OK) {
        note_failure("the first commit failed", 0u, -1, -1);
        return;
    }

    /* three rounds, so both sectors are the write target */
    for (round = 0u; round < 3u; round++) {
        nv_state_t desired = last;
        nv_state_t expected;
        cerberus_flash_t rhal;
        ref_t ref;
        uint32_t total;
        uint32_t v;
        uint32_t cut;

        desired.trials_left = (uint8_t)(round + 1u);

        fcopy(&g_rec, &g_base);
        fpower_on(&g_rec);
        fmake_hal(&g_rec, &rhal);
        expected = desired;
        if (nv_commit(&rhal, NV_BASE_ADDR, &expected) != NV_OK) {
            note_failure("the reference commit failed", 0u, -1, -1);
            return;
        }
        take_ref(&g_rec, &ref);
        total = g_rec.ops;
        if (total != (sector + NV_RECORD_SIZE)) {
            note_failure("a commit is not one erase plus one record", 0u, (int64_t)total, -1);
        }

        for (v = 0u; v < nvar; v++) {
            for (cut = 0u; cut <= (total + 1u); cut++) {
                nv_state_t attempt = desired;
                surv_t prev;
                surv_t after;

                fcopy(&g_c1, &g_base);
                farm(&g_c1, cut, VARIANTS[v].tear, mix(VARIANTS[v].seed, cut));
                fmake_hal(&g_c1, &chal);
                (void)nv_commit(&chal, NV_BASE_ADDR, &attempt); /* may fail: the power went away */

                prev.have = true;
                prev.st = last;
                after = survivor_of(&g_c1);
                if (!survivor_ok(&prev, &ref, cut, &after)) {
                    note_failure("unexpected survivor after a cut during a commit", v, (int64_t)cut, -1);
                }
                if (check_usable && !usable(&g_c1)) {
                    note_failure("state not usable after a cut during a commit", v, (int64_t)cut, -1);
                }
            }
        }

        last = desired;
        if (nv_commit(&bhal, NV_BASE_ADDR, &last) != NV_OK) {
            note_failure("the fault-free commit failed", 0u, -1, -1);
            return;
        }
        if (!same_state(&last, &expected)) {
            note_failure("reference and carried-forward commits disagree", 0u, -1, -1);
        }
    }
}

static void sweep_lifecycle(uint32_t sector)
{
    cerberus_flash_t hal;
    ref_t ref;
    surv_t none;
    uint32_t total;
    uint32_t v;
    uint32_t c1;

    none.have = false;
    none.st = nv_factory_state();

    finit(&g_base, sector);
    fmake_hal(&g_base, &hal);
    if (!lifecycle(&hal)) {
        note_failure("the fault-free lifecycle failed", 0u, -1, -1);
        return;
    }
    take_ref(&g_base, &ref);
    total = g_base.ops;

    for (v = 0u; v < 4u; v++) {
        for (c1 = 0u; c1 <= (total + 1u); c1++) {
            cerberus_flash_t rhal;
            ref_t ref2;
            surv_t after1;
            uint32_t n2;
            uint32_t c2;

            /* first cut, somewhere in the lifecycle */
            finit(&g_c1, sector);
            farm(&g_c1, c1, VARIANTS[v].tear, mix(VARIANTS[v].seed, c1));
            fmake_hal(&g_c1, &hal);
            (void)lifecycle(&hal);

            after1 = survivor_of(&g_c1);
            if (!survivor_ok(&none, &ref, c1, &after1)) {
                note_failure("unexpected survivor after a cut in the lifecycle", v, (int64_t)c1, -1);
            }

            /* fault-free recovery, to size the second sweep */
            fpower_on(&g_c1);
            fcopy(&g_rec, &g_c1);
            fpower_on(&g_rec);
            fmake_hal(&g_rec, &rhal);
            if (recovery_commit(&rhal) != NV_OK) {
                note_failure("recovery commit failed on a survivor", v, (int64_t)c1, -1);
                continue;
            }
            take_ref(&g_rec, &ref2);
            n2 = g_rec.ops;

            /* second cut, somewhere in the recovery commit */
            for (c2 = 0u; c2 <= (n2 + 1u); c2++) {
                surv_t after2;

                fcopy(&g_c2, &g_c1);
                farm(&g_c2, c2, VARIANTS[v].tear, mix(VARIANTS[v].seed ^ 0xABCDu, c2));
                fmake_hal(&g_c2, &hal);
                (void)recovery_commit(&hal);

                after2 = survivor_of(&g_c2);
                if (!survivor_ok(&after1, &ref2, c2, &after2)) {
                    note_failure("unexpected survivor after a second cut", v, (int64_t)c1, (int64_t)c2);
                }
                if (!usable(&g_c2)) {
                    note_failure("state not usable after a second cut", v, (int64_t)c1, (int64_t)c2);
                }
            }

            if (!usable(&g_c1)) {
                note_failure("state not usable after a cut in the lifecycle", v, (int64_t)c1, -1);
            }
        }
    }
}

/* ---- tests ---------------------------------------------------------------------------- */

static void test_fault_model(void)
{
    cerberus_flash_t hal;
    uint8_t b[1];
    uint8_t v;
    uint32_t seed;
    bool low_nibble_ok = true;
    bool saw_untouched = false;
    bool saw_complete = false;

    /* NOR semantics: erased reads 0xFF, programming only clears bits */
    finit(&g_base, 64u);
    fmake_hal(&g_base, &hal);
    (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
    CHECK(b[0] == 0xFFu, "an erased byte reads 0xFF");
    v = 0xF0u;
    (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
    v = 0x3Cu;
    (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
    (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
    CHECK(b[0] == 0x30u, "programming only clears bits");

    /* clean cut: the byte in flight is untouched, then everything fails */
    finit(&g_base, 64u);
    farm(&g_base, 0u, TEAR_CLEAN, 1u);
    fmake_hal(&g_base, &hal);
    v = 0x00u;
    CHECK(hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u) == FLASH_ERR_DEVICE, "the cut write fails");
    (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
    CHECK(b[0] == 0xFFu, "a clean cut leaves the byte in flight untouched");
    CHECK(hal.write(hal.ctx, NV_BASE_ADDR + 1u, &v, 1u) == FLASH_ERR_DEVICE,
          "everything fails after the cut");
    (void)hal.read(hal.ctx, NV_BASE_ADDR + 1u, b, 1u);
    CHECK(b[0] == 0xFFu, "... and nothing is written");

    /* torn program of 0xFF -> 0x0F: the low nibble must stay set, the high
     * nibble can be any subset, and both extremes must show up */
    for (seed = 0u; seed < 256u; seed++) {
        finit(&g_base, 64u);
        farm(&g_base, 0u, TEAR_TORN, seed);
        fmake_hal(&g_base, &hal);
        v = 0x0Fu;
        (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
        (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
        if ((b[0] & 0x0Fu) != 0x0Fu) {
            low_nibble_ok = false;
        }
        if (b[0] == 0xFFu) {
            saw_untouched = true;
        }
        if (b[0] == 0x0Fu) {
            saw_complete = true;
        }
    }
    CHECK(low_nibble_ok, "a torn program never clears a bit that must stay 1");
    CHECK(saw_untouched && saw_complete, "the per-bit tear reaches both extremes");

    /* power back */
    finit(&g_base, 64u);
    farm(&g_base, 0u, TEAR_CLEAN, 1u);
    fmake_hal(&g_base, &hal);
    v = 0x00u;
    (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
    fpower_on(&g_base);
    CHECK(hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u) == FLASH_OK, "the flash works again after power-on");
}

static void test_reference_lifecycle(void)
{
    cerberus_flash_t hal;
    uint32_t i;
    bool seq_ok = true;
    bool active_ok = true;

    finit(&g_base, 64u);
    fmake_hal(&g_base, &hal);
    CHECK(lifecycle(&hal), "the fault-free lifecycle completes");
    CHECK(g_base.log_n == 8u, "it makes 8 commits");
    CHECK(g_base.ops == (8u * (64u + NV_RECORD_SIZE)), "each commit is one erase plus one record");
    for (i = 0u; i < g_base.log_n; i++) {
        const nv_state_t *s = &g_base.log_st[i];

        if (s->seq != (i + 1u)) {
            seq_ok = false;
        }
        if (s->status[nv_slot_index(s->active)] != NV_STATUS_CONFIRMED) {
            active_ok = false;
        }
    }
    CHECK(seq_ok, "sequence numbers are 1..8");
    CHECK(active_ok, "the active slot is Confirmed in every committed state");
}

int main(void)
{
    int before;

    (void)printf("fault model:\n");
    test_fault_model();

    (void)printf("lifecycle reference run:\n");
    test_reference_lifecycle();

    (void)printf("single commit, production sector size (4096), clean + 2 torn patterns:\n");
    before = g_failures;
    sweep_single_commit(4096u, 3u, false);
    CHECK(g_failures == before, "a cut at any byte of a commit never loses the slot state");

    (void)printf("single commit, 64-byte sectors, all variants:\n");
    before = g_failures;
    sweep_single_commit(64u, 4u, true);
    CHECK(g_failures == before, "... and the state is always usable afterwards");

    (void)printf("whole lifecycle, single and double power cuts:\n");
    before = g_failures;
    sweep_lifecycle(64u);
    CHECK(g_failures == before, "no cut, or pair of cuts, loses the slot state or blocks a commit");

    (void)printf("%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
