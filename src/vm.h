#pragma once

#include <stdbool.h>
#include <stdint.h>

#define OP_JRZ  0x00
#define OP_JRNZ 0x01
#define OP_ADD  0x02
#define OP_SET  0x03
#define OP_CPY  0x04
#define OP_MUL  0x05
#define OP_PUTC 0x06
#define OP_GETC 0x07
#define OP_END  0x08

typedef struct {
    bool target : 1;    // some jump lands here
    uint8_t op : 4;
    uint8_t value;
    uint16_t shift;
    int32_t jump;       // for CPY and MUL: source cell, relative to the pointer
} VmCommand;

void vm_run(VmCommand *commands);
