/* Driver for the ICD-002 flash controller, as a cerberus_flash_t.
 *
 * Hardware access is behind fctrl_bus_t, so the logic can be tested on the
 * host against a software model of the controller. app_platform.c will provide
 * the real bus (32-bit loads and stores at 0x0003_0000) when the controller
 * exists in the platform.
 *
 * Rules of ICD-002 section 9: reads are direct, PROGRAM writes DATA then ADDR
 * and LEN then CMD (a partial last word is padded, anything above 256 bytes is
 * split in ascending order), ERASE writes ADDR then CMD, STATUS is read after
 * every command, and the sequence stops at the first command that is not OK. */
#ifndef APP_FLASH_CTRL_H
#define APP_FLASH_CTRL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_platform.h"
#include "cerberus_flash.h"

#define FCTRL_REG_CMD      0x000u
#define FCTRL_REG_ADDR     0x004u
#define FCTRL_REG_LEN      0x008u
#define FCTRL_REG_STATUS   0x00Cu
#define FCTRL_REG_DATA     0x100u

#define FCTRL_CMD_ERASE    1u
#define FCTRL_CMD_PROGRAM  2u

#define FCTRL_STATUS_OK    1u

#define FCTRL_SECTOR       4096u
#define FCTRL_MAX_PROGRAM  256u

typedef struct fctrl_bus {
    void *ctx;
    uint32_t (*read_reg)(void *ctx, uint32_t offset);
    void (*write_reg)(void *ctx, uint32_t offset, uint32_t value);
    /* direct load from the memory-mapped flash; the range is already checked */
    void (*read_flash)(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len);
} fctrl_bus_t;

typedef struct fctrl {
    fctrl_bus_t bus;
    cerberus_flash_t flash;
} fctrl_t;

/* True when [addr, addr + len) lies inside the region. No overflow possible. */
static inline bool fctrl_in_region(uint32_t base, uint32_t size, uint32_t addr, uint32_t len)
{
    return (addr >= base) && (len <= size) && ((addr - base) <= (size - len));
}

/* The regions the application may touch: the two NV sectors and both slots.
 * Same set as the direct-store HAL in app_platform.c. */
static inline bool fctrl_in_flash(uint32_t addr, uint32_t len)
{
    return fctrl_in_region(NV_BASE_ADDR, NV_SECTOR_COUNT * NV_SECTOR_SIZE, addr, len)
        || fctrl_in_region(APP_SLOT_A_BASE, APP_SLOT_SIZE, addr, len)
        || fctrl_in_region(APP_SLOT_B_BASE, APP_SLOT_SIZE, addr, len);
}

/* Start a command and check its result. Only exactly OK is success. */
static inline int32_t fctrl_run(const fctrl_bus_t *b, uint32_t cmd)
{
    b->write_reg(b->ctx, FCTRL_REG_CMD, cmd);
    return (b->read_reg(b->ctx, FCTRL_REG_STATUS) == FCTRL_STATUS_OK) ? FLASH_OK
                                                                      : FLASH_ERR_DEVICE;
}

static inline int32_t fctrl_read(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    const fctrl_t *c = (const fctrl_t *)ctx;

    if ((buf == NULL) || !fctrl_in_flash(addr, len)) {
        return FLASH_ERR_RANGE;
    }
    c->bus.read_flash(c->bus.ctx, addr, buf, len);
    return FLASH_OK;
}

static inline int32_t fctrl_erase_sector(void *ctx, uint32_t addr)
{
    const fctrl_t *c = (const fctrl_t *)ctx;

    if (((addr % FCTRL_SECTOR) != 0u) || !fctrl_in_flash(addr, FCTRL_SECTOR)) {
        return FLASH_ERR_RANGE;
    }
    c->bus.write_reg(c->bus.ctx, FCTRL_REG_ADDR, addr);
    return fctrl_run(&c->bus, FCTRL_CMD_ERASE);
}

static inline int32_t fctrl_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    const fctrl_t *c = (const fctrl_t *)ctx;
    uint32_t done = 0u;

    /* Check everything first, so a bad range changes nothing. */
    if ((data == NULL) || !fctrl_in_flash(addr, len)) {
        return FLASH_ERR_RANGE;
    }
    while (done < len) {
        uint32_t n = len - done;
        uint32_t w;
        int32_t rc;

        if (n > FCTRL_MAX_PROGRAM) {
            n = FCTRL_MAX_PROGRAM;
        }
        for (w = 0u; w < n; w += 4u) {
            uint32_t word = 0xFFFFFFFFu;
            uint32_t k;

            for (k = 0u; (k < 4u) && ((w + k) < n); k++) {
                word &= ~(0xFFu << (8u * k));
                word |= ((uint32_t)data[done + w + k]) << (8u * k);
            }
            c->bus.write_reg(c->bus.ctx, FCTRL_REG_DATA + w, word);
        }
        c->bus.write_reg(c->bus.ctx, FCTRL_REG_ADDR, addr + done);
        c->bus.write_reg(c->bus.ctx, FCTRL_REG_LEN, n);
        rc = fctrl_run(&c->bus, FCTRL_CMD_PROGRAM);
        if (rc != FLASH_OK) {
            return rc;
        }
        done += n;
    }
    return FLASH_OK;
}

/* Set up *c and return the flash descriptor to hand to the NV store and the
 * OTA agent. *c must outlive the descriptor. */
static inline const cerberus_flash_t *fctrl_init(fctrl_t *c, const fctrl_bus_t *bus)
{
    c->bus = *bus;
    c->flash.ctx = c;
    c->flash.sector_size = FCTRL_SECTOR;
    c->flash.read = fctrl_read;
    c->flash.erase_sector = fctrl_erase_sector;
    c->flash.write = fctrl_write;
    return &c->flash;
}

#endif
