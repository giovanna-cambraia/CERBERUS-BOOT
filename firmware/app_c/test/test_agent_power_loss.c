/* Power-loss sweeps for the OTA agent (ota_agent.c) and the slot data it writes.
 *
 * Fault model (same as test_power_loss.c and tests/power_loss.rs), per byte
 * operation, with one byte "in flight" when the power dies:
 *   TEAR_CLEAN: the in-flight byte is left untouched.
 *   TEAR_TORN:  program: each bit the program would clear either made it or
 *               did not (per-bit random subset). erase: arbitrary byte.
 * After the cut every flash operation fails until the power is back.
 * Fixed-seed xorshift, so every failure reproduces.
 *
 * The scenario: the active slot holds a running image, the passive slot holds
 * an older image that is Confirmed. The agent is fed a whole update stream
 * (BEGIN, DATA, DATA, END) and the power is cut at every byte operation.
 * After every cut:
 *   - the NV record is the previous one or the one being committed;
 *   - the active slot is byte-identical to before;
 *   - slot content agrees with its status: Confirmed => the old image is
 *     intact, Pending => the whole new image is there;
 *   - a new agent can redo the update from BEGIN and always ends staged.
 * Then a second cut at (strided) points of the retry, followed by a
 * fault-free third attempt that must still end staged.
 *
 *   test_agent_power_loss
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cerberus_crc32.h"
#include "cerberus_flash.h"
#include "cerberus_le.h"
#include "cerberus_nv.h"
#include "ota_agent.h"
#include "ota_parser.h"

#define MAX_SECTOR  4096u
#define SLOT_MAX    4096u
#define LOG_MAX     32u
#define SLOT_A_BASE 0x40020000u /* same values as mock_flash.h */
#define SLOT_B_BASE 0x40100000u
#define IMG_LEN     300u        /* new image: above the 256-byte header, two DATA frames */
#define OLD_LEN     280u        /* the old image already in the passive slot */

static int g_checks = 0;
static int g_failures = 0;
static const char *g_scenario = "";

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
        (void)printf("  [FAIL] %s [%s] (variant %u, cut %lld, second cut %lld)\n", what, g_scenario,
                     (unsigned)variant, (long long)cut, (long long)cut2);
    }
}

/* ---- fault-injecting NOR flash: NV region plus two slots ------------------------- */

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
    uint32_t slot_size;
    uint32_t ops;      /* byte operations completed since power-on */
    bool armed;
    bool dead;
    uint32_t cut_at;   /* the power dies when ops reaches this value */
    tear_t tear;
    uint64_t rng;
    uint32_t log_n;    /* every fully programmed valid NV record: ops after the write, record */
    uint32_t log_end[LOG_MAX];
    nv_state_t log_st[LOG_MAX];
    uint8_t nv[2u * MAX_SECTOR];
    uint8_t slot[2][SLOT_MAX];
} fflash_t;

static fflash_t g_init; /* the starting flash of the scenario, never modified after setup */
static fflash_t g_c1;   /* after the first cut */
static fflash_t g_c2;   /* after the second cut */
static fflash_t g_tmp;  /* scratch for survivor_of */
static fflash_t g_rec;  /* reference and retry runs */
static fflash_t g_fin;  /* fault-free finishing runs */

static uint8_t g_image[IMG_LEN];
static uint8_t g_stream[1024];
static uint32_t g_stream_len;
static uint32_t g_ai; /* index of the active slot in the current scenario */
static uint32_t g_ti; /* index of the target (passive) slot */
static const uint32_t SLOTS[2] = { SLOT_A_BASE, SLOT_B_BASE };

static void finit(fflash_t *f, uint32_t sector, uint32_t slot_size)
{
    f->sector = sector;
    f->slot_size = slot_size;
    (void)memset(f->nv, 0xFF, sizeof f->nv);
    (void)memset(f->slot, 0xFF, sizeof f->slot);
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
    *dst = *src;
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

/* one byte operation on *p: erase it, or program it with val */
static int32_t fstep(fflash_t *f, uint8_t *p, uint8_t val, bool erase)
{
    if (f->dead) {
        return FLASH_ERR_DEVICE;
    }
    if (f->armed && (f->cut_at == f->ops)) {
        f->dead = true;
        if (f->tear == TEAR_TORN) {
            uint8_t old = *p;
            uint8_t r = next_rand(f);

            if (erase) {
                *p = r;
            } else {
                uint8_t diff = (uint8_t)(old & (uint8_t)~val); /* bits the program would clear */

                *p = (uint8_t)(old ^ (uint8_t)(diff & r));
            }
        }
        return FLASH_ERR_DEVICE;
    }
    f->ops++;
    *p = erase ? 0xFFu : (uint8_t)(*p & val);
    return FLASH_OK;
}

static bool in_win(uint32_t addr, uint32_t len, uint32_t base, uint32_t size)
{
    return (addr >= base) && (len <= size) && ((addr - base) <= (size - len));
}

static uint8_t *resolve(fflash_t *f, uint32_t addr, uint32_t len)
{
    if (in_win(addr, len, NV_BASE_ADDR, 2u * f->sector)) {
        return &f->nv[addr - NV_BASE_ADDR];
    }
    if (in_win(addr, len, SLOT_A_BASE, f->slot_size)) {
        return &f->slot[0][addr - SLOT_A_BASE];
    }
    if (in_win(addr, len, SLOT_B_BASE, f->slot_size)) {
        return &f->slot[1][addr - SLOT_B_BASE];
    }
    return NULL;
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
    fflash_t *f = (fflash_t *)ctx;
    const uint8_t *p = resolve(f, addr, len);
    uint32_t i;

    if (p == NULL) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < len; i++) {
        buf[i] = p[i];
    }
    return FLASH_OK;
}

static int32_t f_erase(void *ctx, uint32_t addr)
{
    fflash_t *f = (fflash_t *)ctx;
    uint8_t *p = resolve(f, addr, f->sector);
    uint32_t i;

    if ((p == NULL) || ((addr % f->sector) != 0u)) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < f->sector; i++) {
        if (fstep(f, &p[i], 0xFFu, true) != FLASH_OK) {
            return FLASH_ERR_DEVICE;
        }
    }
    return FLASH_OK;
}

static int32_t f_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    fflash_t *f = (fflash_t *)ctx;
    uint8_t *p = resolve(f, addr, len);
    uint32_t i;

    if (p == NULL) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < len; i++) {
        if (fstep(f, &p[i], data[i], false) != FLASH_OK) {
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

/* ---- survivors and invariants ------------------------------------------------------ */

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

/* slot content must agree with the status that the surviving record gives it */
static bool slots_consistent(const fflash_t *f, const surv_t *s)
{
    nv_status_t ts;

    if (!s->have) {
        return false;
    }
    /* the active slot is never touched, whatever the state of the update */
    if ((nv_slot_index(s->st.active) != g_ai) || (s->st.status[g_ai] != NV_STATUS_CONFIRMED)) {
        return false;
    }
    if (memcmp(f->slot[g_ai], g_init.slot[g_ai], f->slot_size) != 0) {
        return false;
    }
    ts = s->st.status[g_ti];
    if (ts == NV_STATUS_CONFIRMED) {
        /* the old image is still whole: the erase must not have started */
        return memcmp(f->slot[g_ti], g_init.slot[g_ti], f->slot_size) == 0;
    }
    if (ts == NV_STATUS_PENDING) {
        /* only a completely staged image may be pending */
        return memcmp(f->slot[g_ti], g_image, IMG_LEN) == 0;
    }
    if (ts == NV_STATUS_TESTING) {
        return false; /* only BL2 produces Testing */
    }
    return true; /* Empty, Invalid, Broken: nothing may boot from it */
}

/* ---- the update under test ------------------------------------------------------------ */

static uint32_t build_stream(const uint8_t *img, uint32_t n, uint8_t *out, uint32_t cap)
{
    uint8_t pl[OTA_MAX_PAYLOAD];
    uint32_t used = 0u;
    uint32_t off = 0u;
    uint16_t seq = 0u;

    le_put32(pl, 0u, n);
    used += ota_encode_frame(OTA_TYPE_BEGIN, seq, pl, 4u, &out[used], cap - used);
    seq++;
    while (off < n) {
        uint32_t c = n - off;

        if (c > OTA_DATA_CHUNK) {
            c = OTA_DATA_CHUNK;
        }
        le_put32(pl, 0u, off);
        (void)memcpy(&pl[4], &img[off], c);
        used += ota_encode_frame(OTA_TYPE_DATA, seq, pl, (uint16_t)(c + 4u), &out[used], cap - used);
        seq++;
        off += c;
    }
    le_put32(pl, 0u, crc32_final(crc32_update(CRC32_INIT, img, n)));
    used += ota_encode_frame(OTA_TYPE_END, seq, pl, 4u, &out[used], cap - used);
    return used;
}

/* a fresh agent (the device just booted) is fed the whole stream */
static bool run_update(fflash_t *f)
{
    cerberus_flash_t hal;
    ota_agent_t a;
    uint8_t resp[256];
    ota_feed_result_t r;

    fmake_hal(f, &hal);
    if (!ota_agent_init(&a, &hal, NV_BASE_ADDR, SLOTS, f->slot_size)) {
        note_failure("ota_agent_init refused the configuration", 0u, -1, -1);
        return false;
    }
    r = ota_agent_feed(&a, g_stream, g_stream_len, resp, sizeof resp);
    return r.staged && (r.consumed == g_stream_len);
}

/* the update is fully staged: target Pending, image exact, active slot intact */
static bool staged_ok(const fflash_t *f)
{
    surv_t s = survivor_of(f);

    return s.have && (s.st.status[g_ti] == NV_STATUS_PENDING) && slots_consistent(f, &s);
}

/* power is back and the update is simply redone */
static bool finish_ok(const fflash_t *cut)
{
    fcopy(&g_fin, cut);
    fpower_on(&g_fin);
    if (!run_update(&g_fin)) {
        return false;
    }
    return staged_ok(&g_fin);
}

/* active slot: a running image (0xA5 pattern); passive slot: an older image,
 * Confirmed. Both with a valid NV record. */
static bool setup_initial(uint32_t sector, uint32_t slot_size, bool active_b)
{
    cerberus_flash_t hal;
    nv_state_t st = nv_factory_state();
    uint32_t i;

    g_ai = active_b ? 1u : 0u;
    g_ti = 1u - g_ai;
    finit(&g_init, sector, slot_size);
    (void)memset(g_init.slot[g_ai], 0xA5, slot_size);
    for (i = 0u; i < OLD_LEN; i++) {
        g_init.slot[g_ti][i] = (uint8_t)(((i * 13u) + 5u) & 0xFFu);
    }
    st.active = active_b ? NV_SLOT_B : NV_SLOT_A;
    st.status[0] = NV_STATUS_CONFIRMED;
    st.status[1] = NV_STATUS_CONFIRMED;
    fmake_hal(&g_init, &hal);
    return nv_commit(&hal, NV_BASE_ADDR, &st) == NV_OK;
}

/* ---- sweep ------------------------------------------------------------------------------ */

static void sweep_agent(uint32_t sector, uint32_t slot_size, bool active_b, uint32_t stride,
                        uint32_t nvar, uint32_t stride2)
{
    ref_t ref;
    ref_t ref2;
    surv_t prev;
    uint32_t total;
    uint32_t expect_ops;
    uint32_t v;
    uint32_t c1;

    g_scenario = active_b ? "active slot B" : "active slot A";
    if (!setup_initial(sector, slot_size, active_b)) {
        note_failure("the initial NV record could not be written", 0u, -1, -1);
        return;
    }
    prev = survivor_of(&g_init);

    /* fault-free reference: how many byte operations, which commits */
    fcopy(&g_rec, &g_init);
    fpower_on(&g_rec);
    if (!run_update(&g_rec) || !staged_ok(&g_rec)) {
        note_failure("the fault-free update failed", 0u, -1, -1);
        return;
    }
    take_ref(&g_rec, &ref);
    total = g_rec.ops;
    /* BEGIN commit + erase of the sectors the image covers + data + END commit */
    expect_ops = (2u * (sector + NV_RECORD_SIZE)) + (((IMG_LEN + sector - 1u) / sector) * sector)
                 + IMG_LEN;
    if ((total != expect_ops) || (ref.n != 2u)) {
        note_failure("unexpected operation or commit count in the reference update", 0u,
                     (int64_t)total, (int64_t)ref.n);
    }

    for (v = 0u; v < nvar; v++) {
        for (c1 = 0u; c1 <= (total + 1u); c1 += stride) {
            surv_t after1;
            uint32_t n2;
            uint32_t c2;

            /* first cut, somewhere in the update */
            fcopy(&g_c1, &g_init);
            farm(&g_c1, c1, VARIANTS[v].tear, mix(VARIANTS[v].seed, c1));
            (void)run_update(&g_c1);

            after1 = survivor_of(&g_c1);
            if (!survivor_ok(&prev, &ref, c1, &after1)) {
                note_failure("unexpected NV survivor after a cut during the update", v, (int64_t)c1, -1);
            }
            if (!slots_consistent(&g_c1, &after1)) {
                note_failure("a slot disagrees with its status after a cut", v, (int64_t)c1, -1);
            }

            /* power is back: the update is redone from BEGIN */
            fcopy(&g_rec, &g_c1);
            fpower_on(&g_rec);
            if (!run_update(&g_rec) || !staged_ok(&g_rec)) {
                note_failure("the update cannot be redone after a cut", v, (int64_t)c1, -1);
                continue;
            }
            take_ref(&g_rec, &ref2);
            n2 = g_rec.ops;

            if (stride2 == 0u) {
                continue;
            }

            /* second cut, somewhere in the redo */
            for (c2 = 0u; c2 <= (n2 + 1u); c2 += stride2) {
                surv_t after2;

                fcopy(&g_c2, &g_c1);
                farm(&g_c2, c2, VARIANTS[v].tear, mix(VARIANTS[v].seed ^ 0xABCDu, c2));
                (void)run_update(&g_c2);

                after2 = survivor_of(&g_c2);
                if (!survivor_ok(&after1, &ref2, c2, &after2)) {
                    note_failure("unexpected NV survivor after a second cut", v, (int64_t)c1, (int64_t)c2);
                }
                if (!slots_consistent(&g_c2, &after2)) {
                    note_failure("a slot disagrees with its status after a second cut", v, (int64_t)c1,
                                 (int64_t)c2);
                }
                if (!finish_ok(&g_c2)) {
                    note_failure("the update cannot be finished after two cuts", v, (int64_t)c1,
                                 (int64_t)c2);
                }
            }
        }
    }
}

/* ---- tests --------------------------------------------------------------------------------- */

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
    finit(&g_tmp, 64u, 512u);
    fmake_hal(&g_tmp, &hal);
    (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
    CHECK(b[0] == 0xFFu, "an erased byte reads 0xFF");
    v = 0xF0u;
    (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
    v = 0x3Cu;
    (void)hal.write(hal.ctx, NV_BASE_ADDR, &v, 1u);
    (void)hal.read(hal.ctx, NV_BASE_ADDR, b, 1u);
    CHECK(b[0] == 0x30u, "programming only clears bits");

    /* address windows: NV region and the two slots */
    v = 0x00u;
    CHECK(hal.write(hal.ctx, SLOT_A_BASE, &v, 1u) == FLASH_OK, "slot A is writable");
    CHECK(hal.write(hal.ctx, SLOT_B_BASE + 511u, &v, 1u) == FLASH_OK, "the last byte of slot B is writable");
    CHECK(hal.write(hal.ctx, SLOT_B_BASE + 512u, &v, 1u) == FLASH_ERR_RANGE,
          "a write past the end of a slot is refused");
    CHECK(hal.erase_sector(hal.ctx, SLOT_A_BASE + 1u) == FLASH_ERR_RANGE, "a misaligned erase is refused");
    CHECK(hal.erase_sector(hal.ctx, SLOT_A_BASE) == FLASH_OK, "an aligned erase works");
    (void)hal.read(hal.ctx, SLOT_A_BASE, b, 1u);
    CHECK(b[0] == 0xFFu, "... and leaves the sector erased");

    /* clean cut: the byte in flight is untouched, then everything fails */
    finit(&g_tmp, 64u, 512u);
    farm(&g_tmp, 0u, TEAR_CLEAN, 1u);
    fmake_hal(&g_tmp, &hal);
    v = 0x00u;
    CHECK(hal.write(hal.ctx, SLOT_B_BASE, &v, 1u) == FLASH_ERR_DEVICE, "the cut write fails");
    (void)hal.read(hal.ctx, SLOT_B_BASE, b, 1u);
    CHECK(b[0] == 0xFFu, "a clean cut leaves the byte in flight untouched");
    CHECK(hal.write(hal.ctx, SLOT_B_BASE + 1u, &v, 1u) == FLASH_ERR_DEVICE,
          "everything fails after the cut");

    /* torn program of 0xFF -> 0x0F: the low nibble must stay set, the high
     * nibble can be any subset, and both extremes must show up */
    for (seed = 0u; seed < 256u; seed++) {
        finit(&g_tmp, 64u, 512u);
        farm(&g_tmp, 0u, TEAR_TORN, seed);
        fmake_hal(&g_tmp, &hal);
        v = 0x0Fu;
        (void)hal.write(hal.ctx, SLOT_B_BASE, &v, 1u);
        (void)hal.read(hal.ctx, SLOT_B_BASE, b, 1u);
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
    finit(&g_tmp, 64u, 512u);
    farm(&g_tmp, 0u, TEAR_CLEAN, 1u);
    fmake_hal(&g_tmp, &hal);
    v = 0x00u;
    (void)hal.write(hal.ctx, SLOT_B_BASE, &v, 1u);
    fpower_on(&g_tmp);
    CHECK(hal.write(hal.ctx, SLOT_B_BASE, &v, 1u) == FLASH_OK, "the flash works again after power-on");
}

int main(void)
{
    uint32_t i;
    int before;

    for (i = 0u; i < IMG_LEN; i++) {
        g_image[i] = (uint8_t)(((i * 31u) + 7u) & 0xFFu);
    }
    g_stream_len = build_stream(g_image, IMG_LEN, g_stream, sizeof g_stream);

    (void)printf("fault model:\n");
    test_fault_model();
    CHECK(g_stream_len == (16u + (12u + 4u + OTA_DATA_CHUNK) + (12u + 4u + (IMG_LEN - OTA_DATA_CHUNK)) + 16u),
          "the update stream is BEGIN, two DATA frames and END");

    (void)printf("agent update, 64-byte sectors, active slot A, every cut, 4 variants, second cuts:\n");
    before = g_failures;
    sweep_agent(64u, 512u, false, 1u, 4u, 53u);
    CHECK(g_failures == before, "no cut or pair of cuts breaks the slot invariants or the retry");

    (void)printf("agent update, 64-byte sectors, active slot B:\n");
    before = g_failures;
    sweep_agent(64u, 512u, true, 1u, 4u, 53u);
    CHECK(g_failures == before, "... and the same with the roles of the slots swapped");

    (void)printf("agent update, production sector size (4096), every 13th cut, clean + torn:\n");
    before = g_failures;
    sweep_agent(4096u, 4096u, false, 13u, 2u, 0u);
    CHECK(g_failures == before, "... and at the production geometry");

    (void)printf("%d checks, %d failures\n", g_checks, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
