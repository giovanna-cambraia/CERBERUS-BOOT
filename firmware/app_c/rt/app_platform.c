/* Platform layer of the test application: flash, mailboxes and report.
 *
 * Flash is the plain memory-mapped flash of the current emulated platform:
 * erase and program are direct stores. When the ICD-002 flash controller lands,
 * only the three hal_* functions below change. Nothing else in the application
 * touches flash. */
#include <stddef.h>
#include <stdint.h>

#include "app_platform.h"

#define NV_REGION_SIZE  (NV_SECTOR_COUNT * NV_SECTOR_SIZE)
#define MAILBOX_PAYLOAD (APP_MAILBOX_SIZE - 4u)

/* Report words, as scripts/renode_update.py reads them. */
#define REPORT_MAGIC_WORD     0u
#define REPORT_VERSION_WORD   1u
#define REPORT_SLOT_WORD      2u
#define REPORT_TRIAL_WORD     3u
#define REPORT_CONFIRM_WORD   4u
#define REPORT_STAGED_WORD    5u
#define REPORT_CONSUMED_WORD  6u

/* Set by the linker script: the start of this image's payload, which is the
 * slot base + 0x100. Only its address is used. */
extern const uint8_t app_image_base;

typedef struct {
    uint32_t base;
    uint32_t size;
} region_t;

/* The regions the application may touch: the NV records and both slots. */
static const region_t g_regions[3] = {
    { NV_BASE_ADDR, NV_REGION_SIZE },
    { APP_SLOT_A_BASE, APP_SLOT_SIZE },
    { APP_SLOT_B_BASE, APP_SLOT_SIZE }
};

static volatile uint8_t *byte_at(uint32_t addr)
{
    return (volatile uint8_t *)(uintptr_t)addr;
}

static volatile uint32_t *word_at(uint32_t addr)
{
    return (volatile uint32_t *)(uintptr_t)addr;
}

/* True when [addr, addr + len) lies inside the region. No overflow possible. */
static bool in_region(const region_t *r, uint32_t addr, uint32_t len)
{
    return (addr >= r->base) && (len <= r->size) && ((addr - r->base) <= (r->size - len));
}

/* True when the whole range lies inside one region. */
static bool in_flash(uint32_t addr, uint32_t len)
{
    uint32_t i;

    for (i = 0u; i < 3u; i++) {
        if (in_region(&g_regions[i], addr, len)) {
            return true;
        }
    }
    return false;
}

static int32_t hal_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint32_t i;

    (void)ctx;
    if ((buf == NULL) || !in_flash(addr, len)) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < len; i++) {
        buf[i] = *byte_at(addr + i);
    }
    return FLASH_OK;
}

static int32_t hal_erase_sector(void *ctx, uint32_t addr)
{
    uint32_t i;

    (void)ctx;
    if (((addr % NV_SECTOR_SIZE) != 0u) || !in_flash(addr, NV_SECTOR_SIZE)) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < NV_SECTOR_SIZE; i++) {
        *byte_at(addr + i) = 0xFFu;
    }
    return FLASH_OK;
}

/* NOR semantics: a write can only clear bits (new = old AND data). */
static int32_t hal_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t i;

    (void)ctx;
    if ((data == NULL) || !in_flash(addr, len)) {
        return FLASH_ERR_RANGE;
    }
    for (i = 0u; i < len; i++) {
        volatile uint8_t *p = byte_at(addr + i);

        *p = (uint8_t)(*p & data[i]);
    }
    return FLASH_OK;
}

static const cerberus_flash_t g_flash = {
    NULL, NV_SECTOR_SIZE, hal_read, hal_erase_sector, hal_write
};

const cerberus_flash_t *platform_flash(void)
{
    return &g_flash;
}

/* The slot is decided by where the image is linked. */
nv_slot_t platform_running_slot(void)
{
    const region_t slot_b = { APP_SLOT_B_BASE, APP_SLOT_SIZE };

    return in_region(&slot_b, (uint32_t)(uintptr_t)&app_image_base, 1u) ? NV_SLOT_B : NV_SLOT_A;
}

/* The harness rewrites the length between boots, so it is read every time.
 * A length that cannot fit the mailbox is treated as an empty stream. */
uint32_t platform_rx_length(void)
{
    uint32_t n = *word_at(APP_RX_BASE);

    return (n > MAILBOX_PAYLOAD) ? 0u : n;
}

uint8_t platform_rx_byte(uint32_t index)
{
    if (index >= platform_rx_length()) {
        return 0u;
    }
    return *byte_at(APP_RX_BASE + 4u + index);
}

/* Appends to the reply mailbox. The bytes go in first and the length word last,
 * so a reader never sees a length that covers bytes not written yet. An append
 * that does not fit is dropped whole. */
void platform_tx_append(const uint8_t *data, uint32_t len)
{
    volatile uint32_t *length = word_at(APP_TX_BASE);
    uint32_t used = *length;
    uint32_t i;

    if ((data == NULL) || (len == 0u)) {
        return;
    }
    if ((used > MAILBOX_PAYLOAD) || (len > (MAILBOX_PAYLOAD - used))) {
        return;
    }
    for (i = 0u; i < len; i++) {
        *byte_at(APP_TX_BASE + 4u + used + i) = data[i];
    }
    *length = used + len;
}

/* Seven words: magic first in the layout, but written first as zero and last as
 * the real value, so the magic is only there while the fields are complete. */
void platform_report(uint32_t version, uint32_t slot, uint32_t trial,
                     uint32_t confirm, uint32_t staged, uint32_t consumed)
{
    volatile uint32_t *r = word_at(APP_REPORT_ADDR);

    r[REPORT_MAGIC_WORD] = 0u;
    r[REPORT_VERSION_WORD] = version;
    r[REPORT_SLOT_WORD] = slot;
    r[REPORT_TRIAL_WORD] = trial;
    r[REPORT_CONFIRM_WORD] = confirm;
    r[REPORT_STAGED_WORD] = staged;
    r[REPORT_CONSUMED_WORD] = consumed;
    r[REPORT_MAGIC_WORD] = APP_REPORT_MAGIC;
}

_Noreturn void platform_idle(void)
{
    for (;;) {
        __asm__ volatile ("wfi");
    }
}
