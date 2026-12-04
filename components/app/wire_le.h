#pragma once

#include <stdint.h>

static inline uint16_t read_u16(const uint8_t *bytes)
{
    return bytes[0] | (uint16_t)bytes[1] << 8;
}

static inline uint32_t read_u32(const uint8_t *bytes)
{
    return read_u16(bytes) | ((uint32_t)read_u16(bytes + 2) << 16);
}

static inline void write_u16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = value;
    bytes[1] = value >> 8;
}

static inline void write_u32(uint8_t *bytes, uint32_t value)
{
    write_u16(bytes, value);
    write_u16(bytes + 2, value >> 16);
}
