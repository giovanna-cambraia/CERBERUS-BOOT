/* The ICD-002 driver (app_flash_ctrl.h) against a software model of the flash
 * controller. The model is written from the ICD, not from the driver's
 * constants. Linked only against cerberus_nv.c.
 *
 * Checks: the model refuses bad commands, the driver gives NOR semantics,
 * torn bytes match hand-computed values, power stays off until FI_POWER, a cut
 * inside a split program leaves an exact prefix, and nv_commit survives a cut
 * at every byte operation through the driver (clean and two torn patterns). */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "app_flash_ctrl.h"
#include "cerberus_nv.h"

#define CHECK(cond, ...) \
    do { \
        if (!(cond)) { \
            (void)fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            (void)fprintf(stderr, __VA_ARGS__); \
            (void)fputc('\n', stderr); \
            exit(1); \
        } \
    } while (0)

/* ICD-002 addresses, written out here on purpose. */
#define T_SECTOR   4096u
#define T_BL2      0x40000000u
#define T_SLOT_A   0x40020000u
#define T_SLOT_B   0x40100000u
#define T_NV       0x401E0000u

#define R_CMD      0x000u
#define R_ADDR     0x004u
#define R_LEN      0x008u
#define R_STATUS   0x00Cu
#define R_DATA     0x100u
#define R_CUT_AT   0x200u
#define R_TEAR     0x204u
#define R_SEED     0x208u
#define R_POWER    0x20Cu
#define R_OPS      0x210u

#define ST_OK          1u
#define ST_ERR         2u
#define ST_POWER_FAIL  4u
#define NEVER          0xFFFFFFFFu

/* The model keeps only the sectors that were touched. */
#define M_SECTORS 8u

typedef struct {
    uint32_t key[M_SECTORS];
    uint8_t mem[M_SECTORS][T_SECTOR];
    uint32_t n;
    uint32_t addr, len, status;
    uint8_t data[256];
    uint32_t cut_at, tear, seed, ops;
    uint64_t rng;
    bool dead;
} model_t;

static int m_find(const model_t *m, uint32_t sector)
{
    uint32_t i;

    for (i = 0u; i < m->n; i++) {
        if (m->key[i] == sector) {
            return (int)i;
        }
    }
    return -1;
}

static uint8_t m_byte(const model_t *m, uint32_t addr)
{
    int i = m_find(m, addr / T_SECTOR);

    return (i < 0) ? 0xFFu : m->mem[i][addr % T_SECTOR];
}

static void m_set_byte(model_t *m, uint32_t addr, uint8_t v)
{
    int i = m_find(m, addr / T_SECTOR);

    if (i < 0) {
        uint32_t k;

        CHECK(m->n < M_SECTORS, "model out of sectors");
        i = (int)m->n;
        m->n++;
        m->key[i] = addr / T_SECTOR;
        for (k = 0u; k < T_SECTOR; k++) {
            m->mem[i][k] = 0xFFu;
        }
    }
    m->mem[i][addr % T_SECTOR] = v;
}

static uint8_t m_draw(model_t *m)
{
    uint64_t x = m->rng;

    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    m->rng = x;
    return (uint8_t)((x >> 24) & 0xFFu);
}

/* One byte operation. False when the power dies at this byte. */
static bool m_step(model_t *m, uint32_t addr, uint8_t val, bool erase)
{
    uint8_t old = m_byte(m, addr);

    if (m->ops == m->cut_at) {
        m->dead = true;
        if (m->tear == 1u) {
            uint8_t r = m_draw(m);
            uint8_t torn = erase ? r
                                 : (uint8_t)(old ^ (uint8_t)((uint8_t)(old & (uint8_t)~val) & r));

            m_set_byte(m, addr, torn);
        }
        return false;
    }
    m->ops++;
    m_set_byte(m, addr, erase ? 0xFFu : (uint8_t)(old & val));
    return true;
}

static bool m_in_window(uint32_t addr, uint32_t len)
{
    static const uint32_t base[3] = { T_SLOT_A, T_SLOT_B, T_NV };
    static const uint32_t size[3] = { 0xE0000u, 0xE0000u, 0x20000u };
    uint64_t start = addr;
    uint64_t end = start + len;
    uint32_t i;

    for (i = 0u; i < 3u; i++) {
        if ((start >= base[i]) && (end <= ((uint64_t)base[i] + size[i]))) {
            return true;
        }
    }
    return false;
}

static void m_execute(model_t *m, uint32_t cmd)
{
    uint32_t len;
    bool erase;
    uint32_t i;

    if (m->dead) {
        m->status = ST_POWER_FAIL;
        return;
    }
    if ((cmd == 1u) && ((m->addr % T_SECTOR) == 0u)) {
        len = T_SECTOR;
        erase = true;
    } else if ((cmd == 2u) && (m->len >= 1u) && (m->len <= 256u)) {
        len = m->len;
        erase = false;
    } else {
        m->status = ST_ERR;
        return;
    }
    if (!m_in_window(m->addr, len)) {
        m->status = ST_ERR;
        return;
    }
    for (i = 0u; i < len; i++) {
        if (!m_step(m, m->addr + i, erase ? 0xFFu : m->data[i], erase)) {
            m->status = ST_POWER_FAIL;
            return;
        }
    }
    m->status = ST_OK;
}

static uint32_t bus_read_reg(void *ctx, uint32_t o)
{
    const model_t *m = (const model_t *)ctx;

    switch (o) {
    case R_ADDR:   return m->addr;
    case R_LEN:    return m->len;
    case R_STATUS: return m->status;
    case R_CUT_AT: return m->cut_at;
    case R_TEAR:   return m->tear;
    case R_SEED:   return m->seed;
    case R_OPS:    return m->ops;
    default:
        break;
    }
    if ((o >= R_DATA) && (o < (R_DATA + 256u)) && ((o % 4u) == 0u)) {
        uint32_t i = o - R_DATA;

        return (uint32_t)m->data[i] | ((uint32_t)m->data[i + 1u] << 8)
             | ((uint32_t)m->data[i + 2u] << 16) | ((uint32_t)m->data[i + 3u] << 24);
    }
    return 0u;
}

static void bus_write_reg(void *ctx, uint32_t o, uint32_t v)
{
    model_t *m = (model_t *)ctx;

    switch (o) {
    case R_CMD:    m_execute(m, v); return;
    case R_ADDR:   m->addr = v; return;
    case R_LEN:    m->len = v; return;
    case R_CUT_AT: m->cut_at = v; return;
    case R_TEAR:   m->tear = v; return;
    case R_SEED:   m->seed = v; return;
    case R_POWER:
        m->ops = 0u;
        m->dead = false;
        m->rng = ((uint64_t)m->seed * 0x9E3779B97F4A7C15ull) | 1u;
        return;
    default:
        break;
    }
    if ((o >= R_DATA) && (o < (R_DATA + 256u)) && ((o % 4u) == 0u)) {
        uint32_t i = o - R_DATA;

        m->data[i] = (uint8_t)(v & 0xFFu);
        m->data[i + 1u] = (uint8_t)((v >> 8) & 0xFFu);
        m->data[i + 2u] = (uint8_t)((v >> 16) & 0xFFu);
        m->data[i + 3u] = (uint8_t)((v >> 24) & 0xFFu);
    }
}

static void bus_read_flash(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    const model_t *m = (const model_t *)ctx;
    uint32_t i;

    for (i = 0u; i < len; i++) {
        buf[i] = m_byte(m, addr + i);
    }
}

static void m_init(model_t *m)
{
    uint32_t i;

    m->n = 0u;
    m->addr = 0u;
    m->len = 0u;
    m->status = 0u;
    for (i = 0u; i < 256u; i++) {
        m->data[i] = 0u;
    }
    m->cut_at = NEVER;
    m->tear = 0u;
    m->seed = 0u;
    bus_write_reg(m, R_POWER, 1u);
}

/* Arm a cut in the order the ICD requires: FI_POWER last. */
static void m_arm(model_t *m, uint32_t cut_at, uint32_t tear, uint32_t seed)
{
    bus_write_reg(m, R_CUT_AT, cut_at);
    bus_write_reg(m, R_TEAR, tear);
    bus_write_reg(m, R_SEED, seed);
    bus_write_reg(m, R_POWER, 1u);
}

static const cerberus_flash_t *drv(fctrl_t *c, model_t *m)
{
    fctrl_bus_t bus;

    bus.ctx = m;
    bus.read_reg = bus_read_reg;
    bus.write_reg = bus_write_reg;
    bus.read_flash = bus_read_flash;
    return fctrl_init(c, &bus);
}

static model_t g_main;
static model_t g_work;
static model_t g_ref;

static void test_model_refuses_bad_commands(void)
{
    static const uint32_t cases[9][3] = {
        { 3u, T_NV, 1u },           /* unknown command */
        { 2u, T_NV, 0u },           /* length 0 */
        { 2u, T_NV, 257u },         /* length too big */
        { 2u, T_BL2, 4u },          /* read-only window */
        { 1u, T_BL2, 0u },          /* read-only window */
        { 1u, T_NV + 4u, 0u },      /* misaligned erase */
        { 2u, T_SLOT_B - 1u, 2u },  /* crosses slot A into slot B */
        { 2u, T_NV + 0x20000u, 1u },/* past the flash */
        { 2u, 0xFFFFFFFFu, 2u }     /* address overflow */
    };
    uint32_t i;

    m_init(&g_main);
    CHECK(bus_read_reg(&g_main, R_STATUS) == 0u, "STATUS must be 0 before any command");
    for (i = 0u; i < 9u; i++) {
        bus_write_reg(&g_main, R_ADDR, cases[i][1]);
        bus_write_reg(&g_main, R_LEN, cases[i][2]);
        bus_write_reg(&g_main, R_CMD, cases[i][0]);
        CHECK(bus_read_reg(&g_main, R_STATUS) == ST_ERR, "case %u was not refused", (unsigned)i);
        CHECK(bus_read_reg(&g_main, R_OPS) == 0u, "case %u consumed byte operations", (unsigned)i);
    }
}

static void test_driver_gives_nor_semantics(void)
{
    fctrl_t c;
    const cerberus_flash_t *f;
    uint8_t data[600];
    uint8_t back[602];
    uint8_t b = 0u;
    uint32_t i;

    m_init(&g_main);
    f = drv(&c, &g_main);
    for (i = 0u; i < 600u; i++) {
        data[i] = (uint8_t)(i % 251u);
    }
    CHECK(f->write(f->ctx, T_SLOT_A + 3u, data, 600u) == FLASH_OK, "write failed");
    CHECK(bus_read_reg(&g_main, R_OPS) == 600u, "padding must not be programmed");
    CHECK(f->read(f->ctx, T_SLOT_A + 2u, back, 602u) == FLASH_OK, "read failed");
    CHECK(back[0] == 0xFFu, "byte before the write changed");
    for (i = 0u; i < 600u; i++) {
        CHECK(back[1u + i] == data[i], "byte %u differs", (unsigned)i);
    }
    CHECK(back[601] == 0xFFu, "byte after the write changed");

    {
        const uint8_t a = 0xF0u;
        const uint8_t d = 0x3Cu;

        CHECK(f->write(f->ctx, T_SLOT_B, &a, 1u) == FLASH_OK, "write F0");
        CHECK(f->write(f->ctx, T_SLOT_B, &d, 1u) == FLASH_OK, "write 3C");
    }
    CHECK(f->read(f->ctx, T_SLOT_B, &b, 1u) == FLASH_OK, "read");
    CHECK(b == 0x30u, "NOR AND expected 0x30, got 0x%02X", (unsigned)b);
    CHECK(f->erase_sector(f->ctx, T_SLOT_B) == FLASH_OK, "erase");
    CHECK(f->read(f->ctx, T_SLOT_B, &b, 1u) == FLASH_OK, "read");
    CHECK(b == 0xFFu, "erase must give 0xFF");
}

static void test_driver_range_checks(void)
{
    fctrl_t c;
    const cerberus_flash_t *f;
    const uint8_t z[2] = { 0u, 0u };
    uint8_t b[3];

    m_init(&g_main);
    f = drv(&c, &g_main);
    CHECK(f->erase_sector(f->ctx, T_BL2) == FLASH_ERR_RANGE, "erase BL2");
    CHECK(f->erase_sector(f->ctx, T_NV + 1u) == FLASH_ERR_RANGE, "misaligned erase");
    CHECK(f->erase_sector(f->ctx, T_NV + 2u * T_SECTOR) == FLASH_ERR_RANGE,
          "erase past the two NV sectors");
    CHECK(f->write(f->ctx, T_BL2, z, 1u) == FLASH_ERR_RANGE, "write BL2");
    CHECK(f->write(f->ctx, T_SLOT_B - 1u, z, 2u) == FLASH_ERR_RANGE, "write across slots");
    CHECK(f->write(f->ctx, 0xFFFFFFFFu, z, 2u) == FLASH_ERR_RANGE, "write overflow");
    CHECK(f->write(f->ctx, T_NV, NULL, 1u) == FLASH_ERR_RANGE, "write NULL");
    CHECK(f->read(f->ctx, T_NV + 2u * T_SECTOR - 2u, b, 3u) == FLASH_ERR_RANGE, "read past NV");
    CHECK(f->write(f->ctx, T_NV, z, 0u) == FLASH_OK, "empty write is a no-op");
    CHECK(bus_read_reg(&g_main, R_OPS) == 0u, "range errors must not reach the controller");
    CHECK(bus_read_reg(&g_main, R_STATUS) == 0u, "no command may have run");
}

static void test_torn_bytes_match_hand_computed_values(void)
{
    /* seed 0 gives generator state 1, and the first draw is 0x40 */
    fctrl_t c;
    const cerberus_flash_t *f;
    const uint8_t zero = 0u;

    m_init(&g_main);
    m_arm(&g_main, 0u, 1u, 0u);
    f = drv(&c, &g_main);
    CHECK(f->write(f->ctx, T_NV, &zero, 1u) == FLASH_ERR_DEVICE, "torn program must fail");
    CHECK(m_byte(&g_main, T_NV) == 0xBFu, "torn program: got 0x%02X", (unsigned)m_byte(&g_main, T_NV));

    m_init(&g_main);
    m_arm(&g_main, 0u, 1u, 0u);
    f = drv(&c, &g_main);
    CHECK(f->erase_sector(f->ctx, T_NV) == FLASH_ERR_DEVICE, "torn erase must fail");
    CHECK(m_byte(&g_main, T_NV) == 0x40u, "torn erase: got 0x%02X", (unsigned)m_byte(&g_main, T_NV));
}

static void test_power_stays_off_until_fi_power(void)
{
    fctrl_t c;
    const cerberus_flash_t *f;
    uint8_t eight[8] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u };

    m_init(&g_main);
    m_arm(&g_main, 5u, 0u, 0u);
    f = drv(&c, &g_main);
    CHECK(f->write(f->ctx, T_SLOT_A, eight, 8u) == FLASH_ERR_DEVICE, "cut write");
    CHECK(f->erase_sector(f->ctx, T_NV) == FLASH_ERR_DEVICE, "erase after the cut");
    CHECK(bus_read_reg(&g_main, R_STATUS) == ST_POWER_FAIL, "STATUS must be POWER_FAIL");
    CHECK(bus_read_reg(&g_main, R_OPS) == 5u, "FI_OPS must stop at the cut");

    bus_write_reg(&g_main, R_POWER, 1u);
    CHECK(bus_read_reg(&g_main, R_CUT_AT) == 5u, "FI_POWER must keep the cut setting");
    m_arm(&g_main, NEVER, 0u, 0u);
    CHECK(f->write(f->ctx, T_SLOT_A, eight, 8u) == FLASH_OK, "write after power-on");
}

static void test_cut_in_split_program_leaves_exact_prefix(void)
{
    static const uint8_t zeros[600] = { 0u };
    uint32_t cut;

    for (cut = 0u; cut <= 600u; cut++) {
        fctrl_t c;
        const cerberus_flash_t *f;
        int32_t rc;
        uint32_t i;

        m_init(&g_main);
        m_arm(&g_main, cut, 0u, 0u);
        f = drv(&c, &g_main);
        rc = f->write(f->ctx, T_SLOT_A, zeros, 600u);
        CHECK((rc == FLASH_OK) == (cut == 600u), "cut %u: wrong result %d", (unsigned)cut, (int)rc);
        for (i = 0u; i < 600u; i++) {
            uint8_t want = (i < cut) ? 0x00u : 0xFFu;

            CHECK(m_byte(&g_main, T_SLOT_A + i) == want, "cut %u, byte %u", (unsigned)cut, (unsigned)i);
        }
    }
}

static bool same_state(const nv_state_t *a, const nv_state_t *b)
{
    return (a->seq == b->seq) && (a->active == b->active)
        && (a->status[0] == b->status[0]) && (a->status[1] == b->status[1])
        && (a->trials_left == b->trials_left);
}

static void load_clean(model_t *m, nv_state_t *out, bool *found)
{
    fctrl_t c;
    const cerberus_flash_t *f;

    m_arm(m, NEVER, 0u, 0u);
    f = drv(&c, m);
    CHECK(nv_load(f, NV_BASE_ADDR, out, found) == NV_OK, "nv_load failed");
}

static void test_nv_commit_survives_every_cut(void)
{
    static const uint32_t tears[3] = { 0u, 1u, 1u };
    static const uint32_t seeds[3] = { 0u, 1u, 2u };
    fctrl_t c;
    const cerberus_flash_t *f;
    nv_state_t last = nv_factory_state();
    uint32_t round;

    m_init(&g_main);
    f = drv(&c, &g_main);
    CHECK(nv_commit(f, NV_BASE_ADDR, &last) == NV_OK, "first commit");

    /* three rounds, so both sectors are the write target */
    for (round = 0u; round < 3u; round++) {
        nv_state_t desired = last;
        nv_state_t expected;
        uint32_t total;
        uint32_t v;

        desired.trials_left = (uint8_t)(round + 1u);

        g_ref = g_main;
        m_arm(&g_ref, NEVER, 0u, 0u);
        expected = desired;
        f = drv(&c, &g_ref);
        CHECK(nv_commit(f, NV_BASE_ADDR, &expected) == NV_OK, "reference commit");
        total = bus_read_reg(&g_ref, R_OPS);
        CHECK(total == (T_SECTOR + NV_RECORD_SIZE), "one erase plus one record, got %u", (unsigned)total);

        for (v = 0u; v < 3u; v++) {
            uint32_t cut;

            for (cut = 0u; cut <= total; cut++) {
                nv_state_t attempt = desired;
                nv_state_t after;
                nv_state_t again = desired;
                bool found = false;
                int32_t rc;

                g_work = g_main;
                m_arm(&g_work, cut, tears[v], (seeds[v] * 1000003u) + cut);
                f = drv(&c, &g_work);
                rc = nv_commit(f, NV_BASE_ADDR, &attempt);
                CHECK((rc == NV_OK) == (cut == total), "round %u, cut %u, variant %u: result %d",
                      (unsigned)round, (unsigned)cut, (unsigned)v, (int)rc);

                load_clean(&g_work, &after, &found);
                CHECK(found && (same_state(&after, &last) || same_state(&after, &expected)),
                      "round %u, cut %u, variant %u: survivor seq %u",
                      (unsigned)round, (unsigned)cut, (unsigned)v, (unsigned)after.seq);

                /* the store must still be usable after the cut */
                f = drv(&c, &g_work);
                CHECK(nv_commit(f, NV_BASE_ADDR, &again) == NV_OK,
                      "round %u, cut %u, variant %u: store unusable",
                      (unsigned)round, (unsigned)cut, (unsigned)v);
                load_clean(&g_work, &after, &found);
                CHECK(found && same_state(&after, &again),
                      "round %u, cut %u, variant %u: commit after the cut not stored",
                      (unsigned)round, (unsigned)cut, (unsigned)v);
            }
        }

        f = drv(&c, &g_main);
        last = desired;
        CHECK(nv_commit(f, NV_BASE_ADDR, &last) == NV_OK, "advance commit");
        CHECK(same_state(&last, &expected), "reference and real commit differ");
    }
}

int main(void)
{
    test_model_refuses_bad_commands();
    test_driver_gives_nor_semantics();
    test_driver_range_checks();
    test_torn_bytes_match_hand_computed_values();
    test_power_stays_off_until_fi_power();
    test_cut_in_split_program_leaves_exact_prefix();
    test_nv_commit_survives_every_cut();
    (void)puts("test_flash_ctrl: all passed");
    return 0;
}
