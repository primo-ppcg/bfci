#include <elf.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "compiler.h"

#define TAPE 0x10000000      // where generated programs map their tape

#define emit(...) { \
    uint8_t opcodes[] = { __VA_ARGS__ }; \
    bytecode_append(bytecode, sizeof(opcodes), opcodes); \
}

#define imm8(value) (value) & 0xFF
#define imm16(value) imm8(value), imm8((value) >> 8)
#define imm32(value) imm16(value), imm16((value) >> 16)

void bytecode_deinit(ByteCode bytecode) {
    free(bytecode.ops);
}

static void bytecode_append(ByteCode *bytecode, size_t argc, uint8_t *argv) {
    if(bytecode->length + argc > bytecode->capacity) {
        bytecode->capacity += 256;
        bytecode->ops = realloc(bytecode->ops, bytecode->capacity * sizeof(uint8_t));
    }
    memcpy(&bytecode->ops[bytecode->length], argv, argc * sizeof(uint8_t));
    bytecode->length += argc;
}

static void emit_shift(ByteCode *bytecode, uint16_t shift) {
    if(shift == 0) {
        return;
    }

    if((int16_t)shift == (int8_t)shift) {
        emit(
            /* addw imm8, %si           */  0x66, 0x83, 0xC6, imm8(shift)
        )
    } else {
        emit(
            /* addw imm16, %si          */  0x66, 0x81, 0xC6, imm16(shift)
        )
    }
}

// Jumps back to `target`, whose distance is already known
static void emit_jrne(ByteCode *bytecode, size_t target) {
    int64_t displacement = (int64_t)target - (int64_t)(bytecode->length + 2);

    if(displacement >= INT8_MIN) {
        emit(
            /* jnz rel8                 */  0x75, imm8(displacement)
        )
    } else {
        // the long form ends four bytes later
        displacement -= 4;
        emit(
            /* jnz rel32                */  0x0F, 0x85, imm32(displacement)
        )
    }
}

// The distance of a forward jump is unknown until the code it skips has been
// emitted, so leave room for the long form. Returns the position to patch.
static size_t open_forward(ByteCode *bytecode) {
    size_t position = bytecode->length;
    emit(0, 0, 0, 0, 0, 0)
    return position;
}

// Jump from `position` to here. The skipped code only contains complete loops,
// so its own jumps are unaffected if it moves down. `condition` is the x86
// condition code of the jump.
static void close_forward(ByteCode *bytecode, size_t position, uint8_t condition) {
    size_t skipped = bytecode->length - position - 6;
    uint8_t *branch = &bytecode->ops[position];

    if(skipped <= INT8_MAX) {
        branch[0] = 0x70 | condition;           /* jcc rel8 */
        branch[1] = (uint8_t)skipped;
        memmove(&branch[2], &branch[6], skipped);
        bytecode->length -= 4;
    } else {
        const uint8_t jcc[] = { 0x0F, 0x80 | condition, imm32(skipped) };    /* jcc rel32 */
        memcpy(branch, jcc, sizeof(jcc));
    }
}

// ModRM byte and displacement addressing offset(%rsi)
static void emit_address(ByteCode *bytecode, uint8_t reg, int16_t offset) {
    if(offset == 0) {
        emit(0x06 | (reg << 3))
    } else if(offset == (int8_t)offset) {
        emit(0x46 | (reg << 3), imm8(offset))
    } else {
        emit(0x86 | (reg << 3), imm32(offset))
    }
}

// `offset` is the current cell, relative to %rsi
static void emit_command(ByteCode *bytecode, VmCommand command, int16_t offset, bool load, bool flags_set) {
    if(load) {
        emit(
            /* movzbl source(%rsi), %eax */ 0x0F, 0xB6
        )
        emit_address(bytecode, 0, (int16_t)(offset + command.jump));
    }

    switch(command.op) {
        case OP_JRE:
        case OP_JRNE:
            if(!flags_set) {
                emit(
                    /* cmpb imm8, (%rsi)        */  0x80, 0x3E, imm8(command.value)
                )
            }
            // the caller adds the branch
            break;
        case OP_JRA:
            emit(
                /* cmpb imm8, (%rsi)        */  0x80, 0x3E, imm8(command.value)
            )
            break;
        case OP_ADD:
            emit(
                /* addb imm8, offset(%rsi)  */  0x80
            )
            emit_address(bytecode, 0, offset);
            emit(imm8(command.value))
            break;
        case OP_SET:
            emit(
                /* movb imm8, offset(%rsi)  */  0xC6
            )
            emit_address(bytecode, 0, offset);
            emit(imm8(command.value))
            break;
        case OP_CPY:
            emit(
                /* addb %al, offset(%rsi)   */  0x00
            )
            emit_address(bytecode, 0, offset);
            break;
        case OP_MUL:
            emit(
                /* imul $imm8, %eax, %edi   */  0x6B, 0xF8, imm8(command.value),
                /* addb %dil, offset(%rsi)  */  0x40, 0x00
            )
            emit_address(bytecode, 7, offset);
            break;
        case OP_PUTC:
            emit(
                /* mov %edx, %eax           */  0x89, 0xD0,
                /* mov %edx, %edi           */  0x89, 0xD7,
                /* syscall                  */  0x0F, 0x05
            )
            break;
        case OP_GETC:
            emit(
                /* xor %eax, %eax           */  0x31, 0xC0,
                /* xor %edi, %edi           */  0x31, 0xFF,
                /* syscall                  */  0x0F, 0x05
            )
            break;
        case OP_END:
            emit(
                /* ret                      */  0xC3
            )
            break;
    }
}

ByteCode compile(Program program) {
    ByteCode *bytecode = &(ByteCode) { .length = 0, .capacity = 256, .ops = malloc(256 * sizeof(uint8_t)) };

    size_t *offsets = malloc(program.length * sizeof(size_t));

    // forward jumps still to be patched, innermost last
    struct { size_t end; size_t position; uint8_t condition; } *open = malloc(program.length * sizeof(*open));
    size_t depth = 0;

    // Map the same 64K tape three times in a row and keep %si in the middle view,
    // so that any 16-bit offset from %rsi wraps around the tape. mremap with an
    // old size of zero maps the same pages again.
    emit(
        /* mov $TAPE, %edi          */  0xBF, imm32(TAPE),
        /* mov $65536, %esi         */  0xBE, imm32(65536),
        /* mov $3, %edx             */  0xBA, imm32(3),             // read, write
        /* mov $0x31, %r10d         */  0x41, 0xBA, imm32(0x31),    // shared, fixed, anonymous
        /* xor %r9d, %r9d           */  0x45, 0x31, 0xC9,
        /* mov $9, %eax             */  0xB8, imm32(9),             // mmap: first view
        /* syscall                  */  0x0F, 0x05,

        /* xor %esi, %esi           */  0x31, 0xF6,
        /* mov $65536, %edx         */  0xBA, imm32(65536),
        /* mov $3, %r10d            */  0x41, 0xBA, imm32(3),       // may move, fixed
        /* mov $TAPE+64K, %r8d      */  0x41, 0xB8, imm32(TAPE + 0x10000),
        /* mov $25, %eax            */  0xB8, imm32(25),            // mremap: second view
        /* syscall                  */  0x0F, 0x05,
        /* mov $TAPE+128K, %r8d     */  0x41, 0xB8, imm32(TAPE + 0x20000),
        /* mov $25, %eax            */  0xB8, imm32(25),            // mremap: third view
        /* syscall                  */  0x0F, 0x05,

        /* mov $TAPE+96K-1, %esi    */  0xBE, imm32(TAPE + 0x17FFF),
        /* mov $1, %edx             */  0xBA, imm32(1)
    )

    uint16_t pointer = 0;
    uint16_t offset = 0;    // moves not yet applied to %si
    int32_t cached = -1;    // cell held in AL, if any

    for(size_t i = 0; i < program.length; i++) {
        VmCommand command = program.commands[i];

        // both ways of reaching a jump target must agree on %si
        if(command.target) {
            emit_shift(bytecode, offset);
            offset = 0;
        }

        while(depth > 0 && open[depth - 1].end == i) {
            depth--;
            close_forward(bytecode, open[depth].position, open[depth].condition);
        }

        offsets[i] = bytecode->length;

        pointer += command.shift;
        offset += command.shift;

        // jumps test the cell at %si, and system calls use it
        bool flush = command.op == OP_JRE || command.op == OP_JRNE || command.op == OP_JRA ||
            command.op == OP_PUTC || command.op == OP_GETC;
        bool moved = flush && offset != 0;

        if(flush) {
            emit_shift(bytecode, offset);
            offset = 0;
        }

        // ADD on this cell already compared it with zero, unless something is in between
        bool flags_set = i > 0 && command.value == 0 && !command.target && !moved && command.shift == 0 &&
            program.commands[i - 1].op == OP_ADD;

        bool load = false;

        if(command.target) {
            cached = -1;
        }

        if(command.op == OP_CPY || command.op == OP_MUL) {
            uint16_t source = pointer + command.jump;
            load = cached != source;
            cached = source;
        } else if(command.op == OP_ADD || command.op == OP_SET) {
            if(cached == pointer) {
                cached = -1;
            }
        } else {
            cached = -1;
        }

        emit_command(bytecode, command, (int16_t)offset, load, flags_set);

        if(command.op == OP_JRE || command.op == OP_JRA) {
            open[depth].condition = command.op == OP_JRE ? 0x4 : 0x7;    // jz, ja
            open[depth].end = i + 1 + command.jump;
            open[depth].position = open_forward(bytecode);
            depth++;
        } else if(command.op == OP_JRNE) {
            emit_jrne(bytecode, offsets[i + 1 + command.jump]);
        }
    }

    free(open);
    free(offsets);

    return *bytecode;
}

bool write_executable(ByteCode bytecode, char *path) {
    uint8_t opcodes[] = {
        /* call $9                  */  0xE8, imm32(9),
        /* mov $60, %eax            */  0xB8, imm32(60),
        /* xor %edi, %edi           */  0x31, 0xFF,
        /* syscall                  */  0x0F, 0x05
    };
    ByteCode entry = { .length = sizeof(opcodes), .ops = opcodes };

    const Elf64_Addr vaddr = 0x800000;
    const Elf64_Off hsize = sizeof(Elf64_Ehdr) + sizeof(Elf64_Phdr);
    const Elf64_Xword filesz = hsize + entry.length + bytecode.length;

    Elf64_Ehdr fileheader = {
        .e_ident = { ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB, EV_CURRENT, ELFOSABI_NONE, 0 },
        .e_type = ET_EXEC,
        .e_machine = EM_X86_64,
        .e_version = EV_CURRENT,
        .e_entry = vaddr + hsize,
        .e_phoff = sizeof(Elf64_Ehdr),
        .e_shoff = 0,
        .e_flags = 0,
        .e_ehsize = sizeof(Elf64_Ehdr),
        .e_phentsize = sizeof(Elf64_Phdr),
        .e_phnum = 1,
        .e_shentsize = sizeof(Elf64_Shdr),
        .e_shnum = 0,
        .e_shstrndx = SHN_UNDEF
    };
    Elf64_Phdr progheader = {
        .p_type = PT_LOAD,
        .p_flags = PF_R | PF_X,
        .p_offset = 0,
        .p_vaddr = vaddr,
        .p_paddr = vaddr,
        .p_filesz = filesz,
        .p_memsz = filesz,
        .p_align = 0x1000
    };

    FILE *fp = fopen(path, "w");
    if(fp == NULL) {
        return false;
    }

    fwrite((void *)&fileheader, sizeof(Elf64_Ehdr), 1, fp);
    fwrite((void *)&progheader, sizeof(Elf64_Phdr), 1, fp);
    fwrite(entry.ops, sizeof(uint8_t), entry.length, fp);
    fwrite(bytecode.ops, sizeof(uint8_t), bytecode.length, fp);
    fclose(fp);

    if(chmod(path, 0744) != 0) {
        return false;
    }

    return true;
}
