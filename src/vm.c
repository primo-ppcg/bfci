#include <stdio.h>
#include <unistd.h>

#include "vm.h"

#define vm_op(op) label_##op:
#define vm_go()   pointer += command.shift; goto *OP_LOOKUP[command.op]
#define vm_next() command = *(++commands); vm_go()

void vm_run(VmCommand *commands) {
    static const void *OP_LOOKUP[] = {
        &&label_OP_JRE,
        &&label_OP_JRNE,
        &&label_OP_JRA,
        &&label_OP_ADD,
        &&label_OP_SET,
        &&label_OP_CPY,
        &&label_OP_MUL,
        &&label_OP_PUTC,
        &&label_OP_GETC,
        &&label_OP_END
    };

    register uint16_t pointer = 0;
    uint8_t tape[UINT16_MAX + 1] = { 0 };

    VmCommand command = *commands;

    vm_go();

    vm_op(OP_JRE) {
        if(tape[pointer] == command.value) {
            commands += command.jump;
        }
        vm_next();
    }

    vm_op(OP_JRNE) {
        if(tape[pointer] != command.value) {
            commands += command.jump;
        }
        vm_next();
    }

    vm_op(OP_JRA) {
        if(tape[pointer] > command.value) {
            commands += command.jump;
        }
        vm_next();
    }

    vm_op(OP_ADD) {
        tape[pointer] += command.value;
        vm_next();
    }

    vm_op(OP_SET) {
        tape[pointer] = command.value;
        vm_next();
    }

    vm_op(OP_CPY) {
        tape[pointer] += tape[(uint16_t)(pointer + command.jump)];
        vm_next();
    }

    vm_op(OP_MUL) {
        tape[pointer] += tape[(uint16_t)(pointer + command.jump)] * command.value;
        vm_next();
    }

    vm_op(OP_PUTC) {
        putchar(tape[pointer]);
        vm_next();
    }

    vm_op(OP_GETC) {
        // NB: EOF leaves cell unmodified
        read(STDIN_FILENO, &tape[pointer], 1);
        vm_next();
    }

    vm_op(OP_END) { }
}
