#include <stdlib.h>

#include "analysis.h"
#include "program.h"
#include "lowering.h"

#define NONE SIZE_MAX

// A cell operation not yet written to the program
typedef struct {
    size_t previous;    // earlier pending operation on the same cell
    uint16_t offset;
    uint8_t op;
    uint8_t value;
    uint16_t source;    // cell read by CPY and MUL
    bool dead;
} Pending;

// Cell operations are held back until control flow or I/O, so that operations
// on the same cell can be combined
typedef struct {
    Program program;
    Pending *items;
    size_t count;
    size_t capacity;
    size_t last[UINT16_MAX + 1];    // newest pending operation for each cell
    bool read[UINT16_MAX + 1];      // cell is a source of a pending operation
    uint16_t cursor;                // data pointer after the last command
    bool target;                    // the next command is a jump target
} Emitter;

static void append(Emitter *emitter, VmCommand command, uint16_t offset) {
    command.shift = offset - emitter->cursor;
    command.target = emitter->target;
    emitter->target = false;
    emitter->cursor = offset;
    program_append(&emitter->program, command);
}

static void flush(Emitter *emitter, uint16_t final, bool exact);

static void push(Emitter *emitter, uint16_t offset, uint8_t op, uint8_t value) {
    // reads must stay ordered before later writes to their source
    if(emitter->read[offset]) {
        flush(emitter, offset, false);
    }

    size_t previous = emitter->last[offset];

    if(op == OP_ADD) {
        // fold into an earlier add or set; multiplies in between commute with it
        for(size_t i = previous; i != NONE; i = emitter->items[i].previous) {
            Pending *item = &emitter->items[i];

            if(item->op == OP_ADD || item->op == OP_SET) {
                item->value += value;
                return;
            }
        }
    } else if(op == OP_SET) {
        // everything written to this cell so far is dead
        for(size_t i = previous; i != NONE; i = emitter->items[i].previous) {
            emitter->items[i].dead = true;
        }

        previous = NONE;
    }

    if(emitter->count == emitter->capacity) {
        emitter->capacity = emitter->capacity * 2 + 64;
        emitter->items = realloc(emitter->items, emitter->capacity * sizeof(Pending));
    }

    emitter->items[emitter->count] = (Pending) {
        .previous = previous,
        .offset = offset,
        .op = op,
        .value = value
    };
    emitter->last[offset] = emitter->count++;
}

// cell += source * value
static void push_multiply(Emitter *emitter, uint16_t offset, uint16_t source, uint8_t value) {
    // ...and after earlier writes to it
    if(emitter->last[source] != NONE) {
        flush(emitter, source, false);
    }

    push(emitter, offset, value == 1 ? OP_CPY : OP_MUL, value);
    emitter->items[emitter->count - 1].source = source;
    emitter->read[source] = true;
}

// Write pending operations, leaving those on `final` until last. If `exact`, the
// data pointer must end on `final` because control flow merges here.
static void flush(Emitter *emitter, uint16_t final, bool exact) {
    for(int pass = 0; pass < 2; pass++) {
        for(size_t i = 0; i < emitter->count; i++) {
            Pending item = emitter->items[i];

            if(item.dead || (item.offset == final) != (pass == 1) || (item.op == OP_ADD && item.value == 0)) {
                continue;
            }

            VmCommand command = { .op = item.op, .value = item.value };

            if(item.op == OP_CPY || item.op == OP_MUL) {
                command.jump = (int16_t)(item.source - item.offset);
            }

            append(emitter, command, item.offset);
        }
    }

    for(size_t i = 0; i < emitter->count; i++) {
        emitter->last[emitter->items[i].offset] = NONE;

        if(emitter->items[i].op == OP_CPY || emitter->items[i].op == OP_MUL) {
            emitter->read[emitter->items[i].source] = false;
        }
    }

    emitter->count = 0;

    if(exact && emitter->cursor != final) {
        append(emitter, (VmCommand) { .op = OP_ADD, .value = 0 }, final);
    }
}

// Flush, then write a jump, stack or I/O command. Returns its index.
static size_t barrier(Emitter *emitter, uint8_t op, uint16_t offset) {
    flush(emitter, offset, false);
    append(emitter, (VmCommand) { .op = op }, offset);
    return emitter->program.length - 1;
}

// Jumps count commands, relative to the command following the jump
static void patch(Emitter *emitter, size_t from, size_t to) {
    emitter->program.commands[from].jump = (int32_t)(to - from - 1);
}

// Point the forward jump at `from` to the next command
static void land(Emitter *emitter, size_t from) {
    patch(emitter, from, emitter->program.length);
    emitter->target = true;
}

// Does this command sequence write the cell at `cell` (relative to its start)?
static bool op_writes(const AnnotationOp *op, uint16_t position, uint16_t cell) {
    switch(op->type) {
        case AN_BLOCK:
            return (uint8_t)block_get(&op->block, (uint16_t)(cell - position)) != 0;
        case AN_GETC:
            return (uint16_t)(position + op->net_shift) == cell;
        default:
            return false;
    }
}

// The first inner loop, if it starts on the outer control cell before that cell
// changes, is entered with a nonzero value and needs no test
static size_t nonzero_loop(const Annotation *annotation) {
    uint16_t position = 0;

    for(size_t i = 0; i < annotation->count; i++) {
        const AnnotationOp *op = &annotation->ops[i];

        if(op->type == AN_LOOP) {
            uint16_t entry = position + op->net_shift - op->loop->net_shift;
            return entry == 0 ? i : SIZE_MAX;
        }

        if(op_writes(op, position, 0)) {
            break;
        }

        position += op->net_shift;
    }

    return SIZE_MAX;
}

// Every loop leaves its cell zero. If the body ends on such a cell without
// writing it again, the closing test can never succeed.
static bool ends_on_zero(const Annotation *annotation) {
    uint16_t position = 0;
    bool zero = false;

    for(size_t i = 0; i < annotation->count; i++) {
        const AnnotationOp *op = &annotation->ops[i];

        if(op->type == AN_LOOP) {
            // the exit cell, which differs from the entry for unbalanced loops
            zero = (uint16_t)(position + op->net_shift) == annotation->net_shift;
        } else if(op_writes(op, position, annotation->net_shift)) {
            zero = false;
        }

        position += op->net_shift;
    }

    return zero;
}

static void lower_body(const Annotation *annotation, Emitter *emitter, uint16_t base, bool drop_control, bool loop_body);

// An elided loop whose control cell is at `at`. The body is emitted at most once,
// without its writes to the control, which therefore still holds the value the
// loop was entered with when the multiplies read it.
static void lower_elided(const Annotation *annotation, Emitter *emitter, uint16_t at, bool nonzero) {
    const LoopAnalysis *analysis = annotation->analysis;
    // without a body, a zero control just adds nothing
    bool guarded = analysis->run_body && !nonzero;
    size_t guard = 0;

    if(guarded) {
        guard = barrier(emitter, OP_JRZ, at);
    }

    if(analysis->run_body) {
        lower_body(annotation, emitter, at, true, false);
    }

    // the control takes value * mul iterations to reach zero
    uint8_t mul = mod_inv((uint8_t)-analysis->step);

    for(size_t i = 0; i < analysis->deltas.count; i++) {
        AnnotationDelta delta = analysis->deltas.deltas[i];
        uint16_t offset = at + delta.offset;

        push_multiply(emitter, offset, at, (uint8_t)(delta.delta * mul));

        // one of those iterations has already run
        if(analysis->run_body) {
            push(emitter, offset, OP_ADD, (uint8_t)-delta.delta);
        }
    }

    push(emitter, at, OP_SET, 0);

    if(guarded) {
        flush(emitter, at, true);
        land(emitter, guard);
    }
}

// `base` is where the data pointer starts, in the coordinates of the emitter
static void lower_body(const Annotation *annotation, Emitter *emitter, uint16_t base, bool drop_control, bool loop_body) {
    // a real loop body is entered with a nonzero cell; the root is not
    size_t nonzero = loop_body ? nonzero_loop(annotation) : SIZE_MAX;
    uint16_t position = 0;

    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        switch(op.type) {
            case AN_BLOCK:
                for(size_t j = 0; j < op.block.count; j++) {
                    AnnotationDelta delta = op.block.deltas[j];
                    uint16_t offset = position + delta.offset;

                    // the control of an elided loop is overwritten afterwards
                    if(!(drop_control && offset == 0)) {
                        push(emitter, base + offset, OP_ADD, (uint8_t)delta.delta);
                    }
                }
                break;

            case AN_LOOP: {
                uint16_t exit = base + position + op.net_shift;
                uint16_t entry = exit - op.loop->net_shift;

                if(op.loop->analysis->elidable) {
                    lower_elided(op.loop, emitter, entry, i == nonzero);
                    break;
                }

                bool guarded = i != nonzero;
                bool repeats = !ends_on_zero(op.loop);
                size_t guard = 0;

                if(guarded) {
                    guard = barrier(emitter, OP_JRZ, entry);
                } else if(repeats) {
                    flush(emitter, entry, true);
                }

                size_t body_start = emitter->program.length;

                // the closing jump returns here
                if(repeats) {
                    emitter->target = true;
                }

                lower_body(op.loop, emitter, entry, false, true);

                if(repeats) {
                    size_t back = barrier(emitter, OP_JRNZ, exit);
                    patch(emitter, back, body_start);
                }

                if(guarded) {
                    flush(emitter, exit, true);
                    land(emitter, guard);
                }
                break;
            }

            case AN_PUTC:
            case AN_GETC:
                barrier(emitter, op.type == AN_PUTC ? OP_PUTC : OP_GETC, base + position + op.net_shift);
                break;
        }

        position += op.net_shift;
    }
}

Program lower(const Annotation *annotation) {
    Emitter *emitter = calloc(1, sizeof(*emitter));
    emitter->program = program_init();

    for(size_t i = 0; i <= UINT16_MAX; i++) {
        emitter->last[i] = NONE;
    }

    lower_body(annotation, emitter, 0, false, false);

    flush(emitter, emitter->cursor, false);
    append(emitter, (VmCommand) { .op = OP_END }, emitter->cursor);

    Program program = emitter->program;
    free(emitter->items);
    free(emitter);

    return program;
}
