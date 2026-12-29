/* SPDX-License-Identifier: MIT */
#include "AppleI2cCore.h"

#include <stddef.h>

/*
 * Pin the MTXFIFO/MRXFIFO/SMSTA/CTL bit values against the literal BIT(n)
 * results m1n1's i2c.c computes (types.h: #define BIT(x) (1UL << (x))), so a
 * typo'd shift amount fails the build, not just a unit test.
 */
_Static_assert(NTASI_I2C_MTXFIFO_START == 0x00000100u, "MTXFIFO START = BIT(8)");
_Static_assert(NTASI_I2C_MTXFIFO_STOP == 0x00000200u, "MTXFIFO STOP = BIT(9)");
_Static_assert(NTASI_I2C_MTXFIFO_READ == 0x00000400u, "MTXFIFO READ = BIT(10)");
_Static_assert(NTASI_I2C_MRXFIFO_EMPTY == 0x00000100u, "MRXFIFO EMPTY = BIT(8)");
_Static_assert(NTASI_I2C_SMSTA_XFER_ENDED == 0x08000000u, "SMSTA XFER_ENDED = BIT(27)");
_Static_assert(NTASI_I2C_SMSTA_XFER_BUSY == 0x10000000u, "SMSTA XFER_BUSY = BIT(28)");
_Static_assert(NTASI_I2C_CTL_CLEAR_TX == 0x00000200u, "CTL CLEAR_TX = BIT(9)");
_Static_assert(NTASI_I2C_CTL_CLEAR_RX == 0x00000400u, "CTL CLEAR_RX = BIT(10)");
_Static_assert(NTASI_I2C_CTL_CLEAR_FIFOS == 0x00000600u, "CTL CLEAR_TX | CLEAR_RX");

int ntasi_i2c_mtxfifo_start_word(uint8_t addr, bool read, uint32_t *word)
{
    if (word == NULL)
        return NTASI_I2C_ERR_ARGUMENT;
    if (addr > NTASI_I2C_ADDR_MAX)
        return NTASI_I2C_ERR_ADDRESS;

    *word = NTASI_I2C_MTXFIFO_START | ((uint32_t)addr << 1) | (read ? 1u : 0u);
    return NTASI_I2C_OK;
}

uint32_t ntasi_i2c_mtxfifo_data_word(uint8_t byte, bool stop)
{
    return (uint32_t)byte | (stop ? NTASI_I2C_MTXFIFO_STOP : 0u);
}

int ntasi_i2c_mtxfifo_read_word(size_t count, bool stop, uint32_t *word)
{
    if (word == NULL)
        return NTASI_I2C_ERR_ARGUMENT;
    if (count > NTASI_I2C_MTXFIFO_COUNT_MAX)
        return NTASI_I2C_ERR_COUNT;

    *word = NTASI_I2C_MTXFIFO_READ | (stop ? NTASI_I2C_MTXFIFO_STOP : 0u) | (uint32_t)count;
    return NTASI_I2C_OK;
}

int ntasi_i2c_build_read_request(uint8_t addr, size_t len, uint32_t words[2])
{
    if (words == NULL)
        return NTASI_I2C_ERR_ARGUMENT;
    if (addr > NTASI_I2C_ADDR_MAX)
        return NTASI_I2C_ERR_ADDRESS;
    if (len > NTASI_I2C_MTXFIFO_COUNT_MAX)
        return NTASI_I2C_ERR_COUNT;

    /* i2c_xfer_start_read(dev, addr, len): two writes to PASEMI_FIFO_TX. */
    words[0] = NTASI_I2C_MTXFIFO_START | ((uint32_t)addr << 1) | 1u;
    words[1] = NTASI_I2C_MTXFIFO_READ | NTASI_I2C_MTXFIFO_STOP | (uint32_t)len;
    return NTASI_I2C_OK;
}

void ntasi_i2c_mrxfifo_decode(uint32_t word, uint8_t *byte, bool *empty)
{
    if (byte != NULL)
        *byte = (uint8_t)(word & NTASI_I2C_MRXFIFO_DATA_MASK);
    if (empty != NULL)
        *empty = (word & NTASI_I2C_MRXFIFO_EMPTY) != 0;
}

bool ntasi_i2c_status_xfer_ended(uint32_t status)
{
    return (status & NTASI_I2C_SMSTA_XFER_ENDED) != 0;
}

bool ntasi_i2c_status_xfer_busy(uint32_t status)
{
    return (status & NTASI_I2C_SMSTA_XFER_BUSY) != 0;
}

bool ntasi_i2c_ctl_after_power(uint32_t *kept, uint32_t found, uint32_t *write)
{
    uint32_t setup = found & ~NTASI_I2C_CTL_CLEAR_FIFOS; /* K4 */

    if (kept == NULL || write == NULL || found == 0xFFFFFFFFu)
        return false; /* K3, K6 */
    if (*kept == 0u) {
        if ((setup & NTASI_I2C_CTL_DIVIDER_MASK) != 0u)
            *kept = setup; /* K2 */
        return false;
    }
    if (setup == *kept)
        return false; /* K5 */
    *write = *kept | NTASI_I2C_CTL_CLEAR_FIFOS; /* K1 */
    return true;
}
