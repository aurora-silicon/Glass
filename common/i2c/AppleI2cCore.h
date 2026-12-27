/* SPDX-License-Identifier: MIT */
#ifndef NTASI_APPLE_I2C_H
#define NTASI_APPLE_I2C_H

/*
 * Apple/PASemi I2C controller command-word contract, host-testable seam.
 *
 * Ported from the MIT-licensed m1n1 driver (repos/m1n1/src/i2c.c, i2c.h). I2C
 * is exposed as an SPB peripheral (sensors, PD controllers, etc.) on Apple
 * Silicon platforms.
 *
 * The PASemi I2C block is FIFO based, not register-per-field: a 32-bit word
 * written to the transmit FIFO (MTXFIFO) carries either a data byte or a
 * START/address token or a READ-request token, distinguished by control bits
 * in the same word; a 32-bit word read from the receive FIFO (MRXFIFO) carries
 * a received data byte plus an EMPTY/valid flag. This seam models exactly the
 * bit layouts m1n1 uses to build/parse those words, plus the status/control
 * register bits m1n1 checks/sets, with no MMIO/UEFI/WDK dependencies.
 *
 * Register offsets (m1n1 i2c.c names in comments; MTXFIFO/MRXFIFO/SMSTA/CTL
 * are the names commonly used for this PASemi-derived block elsewhere):
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- Register offsets (m1n1 i2c.c, byte offsets from the device's ADT `reg` base) --- */
#define NTASI_I2C_REG_MTXFIFO 0x00u /* i2c.c: PASEMI_FIFO_TX  -- transmit FIFO (command/data) */
#define NTASI_I2C_REG_MRXFIFO 0x04u /* i2c.c: PASEMI_FIFO_RX  -- receive FIFO (data + EMPTY) */
#define NTASI_I2C_REG_SMSTA   0x14u /* i2c.c: PASEMI_STATUS   -- status register */
#define NTASI_I2C_REG_CTL     0x1Cu /* i2c.c: PASEMI_CONTROL  -- control register */

/*
 * --- MTXFIFO (transmit FIFO command word) bits ---
 * i2c.c:
 *   #define PASEMI_TX_FLAG_READ  BIT(10)
 *   #define PASEMI_TX_FLAG_STOP  BIT(9)
 *   #define PASEMI_TX_FLAG_START BIT(8)
 * Bits[7:0] carry either the outgoing data byte (data/write word) or the
 * requested transfer count (READ-request word) -- both usages OR raw values
 * into the low byte with no explicit mask in m1n1, so a value that does not
 * fit in a byte would corrupt the START/STOP/READ control bits above it.
 */
#define NTASI_I2C_MTXFIFO_START (1u << 8)  /* i2c.c: PASEMI_TX_FLAG_START */
#define NTASI_I2C_MTXFIFO_STOP  (1u << 9)  /* i2c.c: PASEMI_TX_FLAG_STOP */
#define NTASI_I2C_MTXFIFO_READ  (1u << 10) /* i2c.c: PASEMI_TX_FLAG_READ */

/* Low byte: data byte (write word) or requested count (READ-request word). */
#define NTASI_I2C_MTXFIFO_DATA_MASK  0xFFu
#define NTASI_I2C_MTXFIFO_COUNT_MAX  NTASI_I2C_MTXFIFO_DATA_MASK
/* 7-bit I2C address: addr<<1 must stay below MTXFIFO_START (BIT(8)). */
#define NTASI_I2C_ADDR_MAX 0x7Fu

/*
 * --- MRXFIFO (receive FIFO word) bits ---
 * i2c.c:
 *   #define PASEMI_RX_FLAG_EMPTY BIT(8)
 * i2c_xfer_read() reads a u32, tests EMPTY, and on success truncates the word
 * to u8 (`bfr[i] = val;`) to obtain the received byte -- i.e. the data byte
 * lives in the low byte, same layout as MTXFIFO.
 */
#define NTASI_I2C_MRXFIFO_EMPTY     (1u << 8) /* i2c.c: PASEMI_RX_FLAG_EMPTY */
#define NTASI_I2C_MRXFIFO_DATA_MASK 0xFFu

/*
 * --- SMSTA (status register) bits ---
 * i2c.c:
 *   #define PASEMI_STATUS_XFER_BUSY  BIT(28)
 *   #define PASEMI_STATUS_XFER_ENDED BIT(27)
 * i2c_clear_status() writes 0xffffffff to this register (write-1-to-clear).
 */
#define NTASI_I2C_SMSTA_XFER_ENDED (1u << 27) /* i2c.c: PASEMI_STATUS_XFER_ENDED */
#define NTASI_I2C_SMSTA_XFER_BUSY  (1u << 28) /* i2c.c: PASEMI_STATUS_XFER_BUSY */
#define NTASI_I2C_SMSTA_CLEAR_ALL  0xFFFFFFFFu /* i2c.c: i2c_clear_status() write32 value */

/*
 * --- CTL (control register) bits ---
 * i2c.c:
 *   #define PASEMI_CONTROL_CLEAR_RX BIT(10)
 *   #define PASEMI_CONTROL_CLEAR_TX BIT(9)
 * i2c_clear_fifos() does set32(CTL, CLEAR_TX | CLEAR_RX).
 */
#define NTASI_I2C_CTL_CLEAR_TX (1u << 9)  /* i2c.c: PASEMI_CONTROL_CLEAR_TX */
#define NTASI_I2C_CTL_CLEAR_RX (1u << 10) /* i2c.c: PASEMI_CONTROL_CLEAR_RX */
#define NTASI_I2C_CTL_CLEAR_FIFOS (NTASI_I2C_CTL_CLEAR_TX | NTASI_I2C_CTL_CLEAR_RX)
/* Linux i2c-pasemi-core.c CTL_CLK_M: the bus clock's divider. */
#define NTASI_I2C_CTL_DIVIDER_MASK 0xFFu

enum ntasi_i2c_status {
    NTASI_I2C_OK = 0,
    NTASI_I2C_ERR_ARGUMENT = -1, /* NULL out-param */
    NTASI_I2C_ERR_ADDRESS = -2,  /* addr > NTASI_I2C_ADDR_MAX (not a 7-bit address) */
    NTASI_I2C_ERR_COUNT = -3,    /* count > NTASI_I2C_MTXFIFO_COUNT_MAX (would clobber control bits) */
};

/*
 * Build a START + address MTXFIFO word, mirroring i2c.c's
 *   PASEMI_TX_FLAG_START | (addr << 1) | 1        (i2c_xfer_start_read, read)
 *   PASEMI_TX_FLAG_START | (addr << 1)            (i2c_xfer_write, write)
 * Rejects an address that does not fit the 7-bit field (would collide with
 * the START bit) instead of silently truncating it.
 */
int ntasi_i2c_mtxfifo_start_word(uint8_t addr, bool read, uint32_t *word);

/*
 * Build a data-byte MTXFIFO word, mirroring i2c_xfer_write's per-byte loop:
 *   data = bfr[i]; if (last_byte && stop) data |= PASEMI_TX_FLAG_STOP;
 * Cannot fail: byte is already a single byte, and stop only ever sets a bit.
 */
uint32_t ntasi_i2c_mtxfifo_data_word(uint8_t byte, bool stop);

/*
 * Build a READ-request MTXFIFO word, mirroring i2c_xfer_start_read's second
 * write: PASEMI_TX_FLAG_READ | (stop ? PASEMI_TX_FLAG_STOP : 0) | count.
 * Rejects a count that does not fit the low byte (would clobber the
 * START/STOP/READ control bits) instead of silently truncating it.
 */
int ntasi_i2c_mtxfifo_read_word(size_t count, bool stop, uint32_t *word);

/*
 * Build the exact two-word sequence i2c_xfer_start_read(dev, addr, len)
 * writes to MTXFIFO: a START|addr<<1|1 word, then a READ|STOP|len word.
 * words[0] and words[1] are written only on NTASI_I2C_OK.
 */
int ntasi_i2c_build_read_request(uint8_t addr, size_t len, uint32_t words[2]);

/*
 * Decode an MRXFIFO word: the received data byte (low byte, valid only when
 * not empty) and the EMPTY/valid flag, mirroring i2c_xfer_read's
 * `val & PASEMI_RX_FLAG_EMPTY` test and `bfr[i] = val` truncation.
 */
void ntasi_i2c_mrxfifo_decode(uint32_t word, uint8_t *byte, bool *empty);

/* SMSTA decoders, mirroring the poll32()/status checks in i2c.c. */
bool ntasi_i2c_status_xfer_ended(uint32_t status);
bool ntasi_i2c_status_xfer_busy(uint32_t status);

/*
 * The control word across a power loss. The boot loader sets the block up (bus clock divider,
 * enable bit) and the transfers here only ever set the two FIFO clear bits on top, so a sleep that
 * takes the block's power leaves it at its reset value and every transfer after it times out. Linux
 * writes the whole word again (pasemi_i2c_hw_init()).
 *
 * K1. The block lost power: the word found is not the one kept. The kept one goes back.
 * K2. The first use of a boot. Nothing is kept yet: the word found is the loader's and is kept, and
 *     nothing is written.
 * K3. A first use that finds no divider, or a block that does not answer (all ones). No word is made
 *     up and none is kept, so a later use can still keep a good one.
 * K4. The clear bits are commands, not setup: they are not kept and do not count as a difference.
 * K5. The block kept its power: nothing is written.
 * K6. The block does not answer although a word is kept: nothing is written to it.
 *
 * Returns true if *write has to go to CTL. *kept starts at 0 and belongs to one controller.
 */
bool ntasi_i2c_ctl_after_power(uint32_t *kept, uint32_t found, uint32_t *write);

#endif
