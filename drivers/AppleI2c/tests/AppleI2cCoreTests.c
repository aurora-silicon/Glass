/* SPDX-License-Identifier: MIT */
#include "../AppleI2cCore.h"

#include <stdio.h>
#include <stdlib.h>

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("apple-i2c: FAIL: %s\n", what);
        exit(1);
    }
}

static void test_register_offsets(void)
{
    /* i2c.c: PASEMI_FIFO_TX/PASEMI_FIFO_RX/PASEMI_STATUS/PASEMI_CONTROL. */
    check(NTASI_I2C_REG_MTXFIFO == 0x00u, "MTXFIFO offset 0x00");
    check(NTASI_I2C_REG_MRXFIFO == 0x04u, "MRXFIFO offset 0x04");
    check(NTASI_I2C_REG_SMSTA == 0x14u, "SMSTA offset 0x14");
    check(NTASI_I2C_REG_CTL == 0x1Cu, "CTL offset 0x1c");
}

static void test_bit_constants(void)
{
    /* i2c.c: #define BIT(x) (1UL << (x)). */
    check(NTASI_I2C_MTXFIFO_START == 0x100u, "MTXFIFO_START = BIT(8)");
    check(NTASI_I2C_MTXFIFO_STOP == 0x200u, "MTXFIFO_STOP = BIT(9)");
    check(NTASI_I2C_MTXFIFO_READ == 0x400u, "MTXFIFO_READ = BIT(10)");
    check(NTASI_I2C_MRXFIFO_EMPTY == 0x100u, "MRXFIFO_EMPTY = BIT(8)");
    check(NTASI_I2C_SMSTA_XFER_ENDED == 0x08000000u, "SMSTA_XFER_ENDED = BIT(27)");
    check(NTASI_I2C_SMSTA_XFER_BUSY == 0x10000000u, "SMSTA_XFER_BUSY = BIT(28)");
    check(NTASI_I2C_CTL_CLEAR_TX == 0x200u, "CTL_CLEAR_TX = BIT(9)");
    check(NTASI_I2C_CTL_CLEAR_RX == 0x400u, "CTL_CLEAR_RX = BIT(10)");
    check(NTASI_I2C_CTL_CLEAR_FIFOS == 0x600u, "CTL_CLEAR_FIFOS = CLEAR_TX|CLEAR_RX");
    check(NTASI_I2C_SMSTA_CLEAR_ALL == 0xFFFFFFFFu, "SMSTA_CLEAR_ALL = 0xffffffff");
    check(NTASI_I2C_MTXFIFO_DATA_MASK == 0xFFu, "MTXFIFO data mask 0xff");
    check(NTASI_I2C_MRXFIFO_DATA_MASK == 0xFFu, "MRXFIFO data mask 0xff");
    check(NTASI_I2C_MTXFIFO_COUNT_MAX == 0xFFu, "MTXFIFO count max 0xff");
    check(NTASI_I2C_ADDR_MAX == 0x7Fu, "7-bit address max 0x7f");
}

static void test_start_word(void)
{
    uint32_t w = 0;

    /* i2c_xfer_write start (write direction, no read bit):
     *   PASEMI_TX_FLAG_START | (addr << 1)
     * addr=0x50 -> 0x100 | 0xA0 = 0x1A0. */
    check(ntasi_i2c_mtxfifo_start_word(0x50, false, &w) == NTASI_I2C_OK, "start write ok");
    check(w == 0x1A0u, "start write addr 0x50 -> 0x1A0");

    /* i2c_xfer_start_read start (read direction):
     *   PASEMI_TX_FLAG_START | (addr << 1) | 1
     * addr=0x50 -> 0x100 | 0xA0 | 1 = 0x1A1. */
    check(ntasi_i2c_mtxfifo_start_word(0x50, true, &w) == NTASI_I2C_OK, "start read ok");
    check(w == 0x1A1u, "start read addr 0x50 -> 0x1A1");

    /* Max 7-bit address 0x7F: addr<<1 = 0xFE, does not touch START (0x100). */
    check(ntasi_i2c_mtxfifo_start_word(0x7F, false, &w) == NTASI_I2C_OK, "start max addr ok");
    check(w == 0x1FEu, "start max addr write -> 0x1FE");
    check(ntasi_i2c_mtxfifo_start_word(0x7F, true, &w) == NTASI_I2C_OK, "start max addr read ok");
    check(w == 0x1FFu, "start max addr read -> 0x1FF");

    /* addr=0 is legal (general call address is caller's concern, not ours). */
    check(ntasi_i2c_mtxfifo_start_word(0x00, false, &w) == NTASI_I2C_OK, "start addr0 ok");
    check(w == 0x100u, "start addr0 -> 0x100 (bare START)");
}

static void test_data_word(void)
{
    /* Round-trip pinned by the task: write byte 0xAB with STOP.
     * i2c_xfer_write: data = bfr[i]; if (last && stop) data |= PASEMI_TX_FLAG_STOP;
     * 0xAB | 0x200 = 0x2AB. */
    check(ntasi_i2c_mtxfifo_data_word(0xAB, true) == 0x2ABu, "data 0xAB + STOP -> 0x2AB");
    check(ntasi_i2c_mtxfifo_data_word(0xAB, false) == 0x00ABu, "data 0xAB no STOP -> 0x00AB");
    check(ntasi_i2c_mtxfifo_data_word(0x00, false) == 0x0000u, "data 0x00 -> 0x0000");
    check(ntasi_i2c_mtxfifo_data_word(0xFF, true) == 0x2FFu, "data 0xFF + STOP -> 0x2FF");
}

static void test_read_word(void)
{
    uint32_t w = 0;

    /* Hand-worked: read of 4 bytes with STOP.
     * PASEMI_TX_FLAG_READ | PASEMI_TX_FLAG_STOP | 4 = 0x400 | 0x200 | 4 = 0x604. */
    check(ntasi_i2c_mtxfifo_read_word(4, true, &w) == NTASI_I2C_OK, "read 4+stop ok");
    check(w == 0x604u, "read 4 bytes + STOP -> 0x604");

    /* Without STOP: 0x400 | 4 = 0x404. */
    check(ntasi_i2c_mtxfifo_read_word(4, false, &w) == NTASI_I2C_OK, "read 4 no stop ok");
    check(w == 0x404u, "read 4 bytes no STOP -> 0x404");

    /* count=0, no stop: bare READ = 0x400. */
    check(ntasi_i2c_mtxfifo_read_word(0, false, &w) == NTASI_I2C_OK, "read 0 ok");
    check(w == 0x400u, "read 0 bytes -> 0x400");

    /* Max count 0xFF + STOP: 0x400 | 0x200 | 0xFF = 0x6FF. */
    check(ntasi_i2c_mtxfifo_read_word(0xFF, true, &w) == NTASI_I2C_OK, "read max ok");
    check(w == 0x6FFu, "read 0xFF bytes + STOP -> 0x6FF");
}

static void test_build_read_request(void)
{
    uint32_t words[2] = {0, 0};

    /* Hand-worked: i2c_xfer_start_read(dev, addr=0x50, len=3) writes:
     *   write32(FIFO_TX, START | (0x50<<1) | 1)        = 0x100|0xA0|1 = 0x1A1
     *   write32(FIFO_TX, READ | STOP | 3)               = 0x400|0x200|3 = 0x603
     */
    check(ntasi_i2c_build_read_request(0x50, 3, words) == NTASI_I2C_OK, "build read req ok");
    check(words[0] == 0x1A1u, "read req word0 (START|addr|R) -> 0x1A1");
    check(words[1] == 0x603u, "read req word1 (READ|STOP|len) -> 0x603");
}

static void test_smbus_read_sequence(void)
{
    /*
     * Full hand-worked trace of i2c_smbus_read(dev, addr=0x50, reg=0x03, len=2):
     *   i2c_xfer_write(dev, 0x50, start=1, stop=0, &reg, 1):
     *     write32(FIFO_TX, START | (0x50<<1))       -- write direction, no |1
     *     write32(FIFO_TX, reg)                     -- last byte, stop=0: no STOP bit
     *   i2c_xfer_start_read(dev, 0x50, len+1=3):
     *     write32(FIFO_TX, START | (0x50<<1) | 1)
     *     write32(FIFO_TX, READ | STOP | 3)
     */
    uint32_t w = 0;
    uint32_t read_words[2] = {0, 0};

    check(ntasi_i2c_mtxfifo_start_word(0x50, false, &w) == NTASI_I2C_OK, "smbus start-write ok");
    check(w == 0x1A0u, "smbus reg-write START word -> 0x1A0");

    check(ntasi_i2c_mtxfifo_data_word(0x03, false) == 0x0003u, "smbus reg byte -> 0x0003");

    check(ntasi_i2c_build_read_request(0x50, 3, read_words) == NTASI_I2C_OK,
          "smbus read-request ok");
    check(read_words[0] == 0x1A1u, "smbus read START word -> 0x1A1");
    check(read_words[1] == 0x603u, "smbus read count word -> 0x603");
}

static void test_mrxfifo_decode(void)
{
    uint8_t byte = 0xFF;
    bool empty = false;

    /* Valid byte 0x41 ('A'), EMPTY clear. */
    ntasi_i2c_mrxfifo_decode(0x00000041u, &byte, &empty);
    check(byte == 0x41u, "mrxfifo byte 0x41");
    check(!empty, "mrxfifo not empty");

    /* EMPTY set (bit 8): no valid byte, regardless of low-byte bits. */
    ntasi_i2c_mrxfifo_decode(0x00000141u, &byte, &empty);
    check(empty, "mrxfifo empty flag set");

    /* Low byte is masked out of any upper garbage bits. */
    ntasi_i2c_mrxfifo_decode(0xDEADBEEFu, &byte, &empty);
    check(byte == 0xEFu, "mrxfifo masks upper garbage to low byte 0xEF");
    check(!empty, "mrxfifo 0xDEADBEEF: bit8 clear (0xEF has no bit8) -> not empty");

    /* NULL out-params are tolerated (no crash, nothing written to a NULL). */
    ntasi_i2c_mrxfifo_decode(0x00000100u, NULL, NULL);
}

static void test_status_decode(void)
{
    check(ntasi_i2c_status_xfer_ended(0x08000000u), "status XFER_ENDED set");
    check(!ntasi_i2c_status_xfer_busy(0x08000000u), "status XFER_ENDED only: busy clear");

    check(ntasi_i2c_status_xfer_busy(0x10000000u), "status XFER_BUSY set");
    check(!ntasi_i2c_status_xfer_ended(0x10000000u), "status XFER_BUSY only: ended clear");

    check(ntasi_i2c_status_xfer_ended(0x18000000u), "status both: ended set");
    check(ntasi_i2c_status_xfer_busy(0x18000000u), "status both: busy set");

    check(!ntasi_i2c_status_xfer_ended(0x00000000u), "status clear: ended clear");
    check(!ntasi_i2c_status_xfer_busy(0x00000000u), "status clear: busy clear");

    check(ntasi_i2c_status_xfer_ended(NTASI_I2C_SMSTA_CLEAR_ALL), "all-ones: ended set");
    check(ntasi_i2c_status_xfer_busy(NTASI_I2C_SMSTA_CLEAR_ALL), "all-ones: busy set");
}

static void test_rejects(void)
{
    uint32_t w = 0;
    uint32_t words[2] = {0, 0};

    /* Address must fit the 7-bit field (addr<<1 must not reach BIT(8)). */
    check(ntasi_i2c_mtxfifo_start_word(0x80, false, &w) == NTASI_I2C_ERR_ADDRESS,
          "reject addr 0x80");
    check(ntasi_i2c_mtxfifo_start_word(0xFF, true, &w) == NTASI_I2C_ERR_ADDRESS,
          "reject addr 0xff");

    /* Count must fit the low byte (would otherwise clobber START/STOP/READ). */
    check(ntasi_i2c_mtxfifo_read_word(0x100, false, &w) == NTASI_I2C_ERR_COUNT,
          "reject count 0x100");
    check(ntasi_i2c_mtxfifo_read_word((size_t)1 << 20, true, &w) == NTASI_I2C_ERR_COUNT,
          "reject huge count");

    /* build_read_request propagates both checks. */
    check(ntasi_i2c_build_read_request(0x80, 1, words) == NTASI_I2C_ERR_ADDRESS,
          "build reject addr");
    check(ntasi_i2c_build_read_request(0x50, 0x100, words) == NTASI_I2C_ERR_COUNT,
          "build reject count");

    /* NULL out-param guards. */
    check(ntasi_i2c_mtxfifo_start_word(0x50, false, NULL) == NTASI_I2C_ERR_ARGUMENT,
          "start null out");
    check(ntasi_i2c_mtxfifo_read_word(1, false, NULL) == NTASI_I2C_ERR_ARGUMENT,
          "read null out");
    check(ntasi_i2c_build_read_request(0x50, 1, NULL) == NTASI_I2C_ERR_ARGUMENT,
          "build read req null out");
}

static void test_ctl_after_power(void)
{
    uint32_t kept = 0u, w = 0xDEADu;

    /* K3: neither a dead block nor one without a divider is taken for the loader's setup. */
    check(!ntasi_i2c_ctl_after_power(&kept, 0xFFFFFFFFu, &w) && kept == 0u, "K3: all ones not kept");
    check(!ntasi_i2c_ctl_after_power(&kept, 0x900u, &w) && kept == 0u, "K3: no divider not kept");
    check(w == 0xDEADu, "K3: nothing to write");

    /* K2, K4: the loader's word is kept without the clear bits, and nothing is written. */
    check(!ntasi_i2c_ctl_after_power(&kept, 0xF0Fu, &w), "K2: first use writes nothing");
    check(kept == 0x90Fu, "K2, K4: enable, jam and divider kept, clear bits not");

    /* K5, K4: still set up. */
    check(!ntasi_i2c_ctl_after_power(&kept, 0x90Fu, &w), "K5: same word, no write");
    check(!ntasi_i2c_ctl_after_power(&kept, 0xF0Fu, &w), "K4: clear bits are no difference");
    check(w == 0xDEADu, "K5: nothing to write");

    /* K1: reset value, or only a part of the setup left. */
    check(ntasi_i2c_ctl_after_power(&kept, 0u, &w) && w == 0xF0Fu, "K1: whole word back, FIFOs clear");
    w = 0u;
    check(ntasi_i2c_ctl_after_power(&kept, 0x00Fu, &w) && w == 0xF0Fu, "K1: a lost enable bit counts");
    w = 0u;
    check(ntasi_i2c_ctl_after_power(&kept, 0x904u, &w) && w == 0xF0Fu, "K1: a changed divider counts");
    check(kept == 0x90Fu, "K1: the kept word stays");

    /* K6 */
    w = 0xDEADu;
    check(!ntasi_i2c_ctl_after_power(&kept, 0xFFFFFFFFu, &w) && w == 0xDEADu, "K6: dead block left alone");
}

int main(void)
{
    test_ctl_after_power();
    test_register_offsets();
    test_bit_constants();
    test_start_word();
    test_data_word();
    test_read_word();
    test_build_read_request();
    test_smbus_read_sequence();
    test_mrxfifo_decode();
    test_status_decode();
    test_rejects();
    printf("apple-i2c: MTXFIFO/MRXFIFO command-word contract passed\n");
    return 0;
}
