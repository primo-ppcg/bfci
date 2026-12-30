#include <string.h>

#include "analysis.h"

// Value of a cell relative to the start of one iteration of the loop under test
typedef enum {
    V_ENTRY,    // value at iteration start + v
    V_KNOWN,    // exactly v
    V_TOP       // anything
} Kind;

typedef struct {
    uint16_t offset;
    uint8_t kind;
    uint8_t v;
} Cell;

typedef struct {
    size_t count;
    size_t capacity;
    Cell *cells;
} State;

uint8_t mod_inv(uint16_t a) {
    uint16_t x = 0;
    uint16_t u = 1;
    uint16_t n = 256;

    while(a != 0) {
        uint16_t tmpx = x;
        x = u;
        u = tmpx - (n / a) * u;

        uint16_t tmpa = a;
        a = n % a;
        n = tmpa;
    }

    return (uint8_t)(x & 0xFF);
}

// Cells stay sorted by offset; a missing cell is V_ENTRY + 0
static Cell *state_cell(State *state, uint16_t offset) {
    size_t low = 0;
    size_t high = state->count;

    while(low < high) {
        size_t mid = low + (high - low) / 2;

        if(state->cells[mid].offset < offset) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }

    if(low == state->count || state->cells[low].offset != offset) {
        if(state->count == state->capacity) {
            state->capacity = state->capacity * 2 + 8;
            state->cells = realloc(state->cells, state->capacity * sizeof(Cell));
        }

        memmove(&state->cells[low + 1], &state->cells[low], (state->count - low) * sizeof(Cell));
        state->cells[low] = (Cell) { .offset = offset, .kind = V_ENTRY, .v = 0 };
        state->count++;
    }

    return &state->cells[low];
}

static void sim_body(State *state, const Annotation *annotation, uint16_t base);

// Forget everything a loop might write
static void sim_clobber(State *state, const Annotation *annotation, uint16_t base) {
    uint16_t position = 0;

    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        if(op.type == AN_BLOCK) {
            for(size_t j = 0; j < op.block.count; j++) {
                state_cell(state, base + position + op.block.deltas[j].offset)->kind = V_TOP;
            }
        } else if(op.type == AN_LOOP) {
            sim_clobber(state, op.loop, base + position + op.net_shift - op.loop->net_shift);
        }

        position += op.net_shift;
    }
}

// Effect of running a whole (elidable, therefore terminating) loop at `at`
static void sim_loop(State *state, const Annotation *loop, uint16_t at) {
    Cell control = *state_cell(state, at);

    if(control.kind == V_KNOWN) {
        const LoopAnalysis *analysis = loop->analysis;
        uint8_t trips = control.v * mod_inv((uint8_t)-analysis->step);

        // Run the literal iteration, then apply the solved remainder at once
        if(analysis->run_body && trips > 0) {
            sim_body(state, loop, at);
            trips--;
        }

        for(size_t i = 0; i < analysis->deltas.count; i++) {
            AnnotationDelta delta = analysis->deltas.deltas[i];
            state_cell(state, at + delta.offset)->v += (uint8_t)(delta.delta * trips);
        }

        Cell *cell = state_cell(state, at);
        cell->kind = V_KNOWN;
        cell->v = 0;
    } else {
        sim_clobber(state, loop, at);
        Cell *cell = state_cell(state, at);
        cell->kind = V_KNOWN;
        cell->v = 0;
    }
}

static void sim_body(State *state, const Annotation *annotation, uint16_t base) {
    uint16_t position = 0;

    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        if(op.type == AN_BLOCK) {
            for(size_t j = 0; j < op.block.count; j++) {
                Cell *cell = state_cell(state, base + position + op.block.deltas[j].offset);
                cell->v += (uint8_t)op.block.deltas[j].delta;
            }
        } else if(op.type == AN_LOOP) {
            sim_loop(state, op.loop, base + position + op.net_shift - op.loop->net_shift);
        }

        position += op.net_shift;
    }
}

// Start a new iteration: keep what is known, everything else becomes symbolic
static void state_rebase(State *state) {
    for(size_t i = 0; i < state->count; i++) {
        if(state->cells[i].kind != V_KNOWN) {
            state->cells[i].kind = V_ENTRY;
            state->cells[i].v = 0;
        }
    }
}

// The trip count is only solvable if each iteration steps the control evenly
static bool control_steps_by(State *state, uint8_t step) {
    Cell *control = state_cell(state, 0);
    return control->kind == V_ENTRY && control->v == step;
}

// After `peel` literal iterations (0 or 1), do all remaining iterations add the same
// constants? If so, record them in `deltas`.
static bool is_steady(const Annotation *annotation, uint8_t step, bool peel, Block *deltas) {
    State state = { 0 };

    if(peel) {
        state_rebase(&state);
        sim_body(&state, annotation, 0);

        if(!control_steps_by(&state, step)) {
            free(state.cells);
            return false;
        }
    }

    state_rebase(&state);

    State before = state;
    before.cells = malloc(state.count * sizeof(Cell) + 1);
    memcpy(before.cells, state.cells, state.count * sizeof(Cell));
    before.capacity = state.count;

    sim_body(&state, annotation, 0);

    bool steady = control_steps_by(&state, step);

    for(size_t i = 0; steady && i < state.count; i++) {
        Cell end = state.cells[i];
        Cell start = *state_cell(&before, end.offset);

        if(start.kind == V_KNOWN) {
            steady = end.kind == V_KNOWN && end.v == start.v;
        } else if(end.kind == V_ENTRY) {
            if(end.v != 0 && end.offset != 0) {
                block_add(deltas, end.offset, end.v);
            }
        } else {
            steady = false;
        }
    }

    free(state.cells);
    free(before.cells);
    return steady;
}

static void analyze_loop(const Annotation *annotation, LoopAnalysis *analysis) {
    if(annotation->net_shift != 0 || annotation->has_io) {
        return;
    }

    uint16_t position = 0;
    uint8_t base_delta = 0;
    bool has_loops = false;

    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        if(op.type == AN_BLOCK) {
            base_delta += (uint8_t)block_get(&op.block, (uint16_t)-position);
        } else {
            const LoopAnalysis *child = op.loop->analysis;

            if(!child->elidable) {
                return;
            }

            has_loops = true;
        }

        position += op.net_shift;
    }

    // The control must step by an odd amount so the trip count is solvable
    if((base_delta & 1) == 0) {
        return;
    }

    // Inner loops leave cells that are only predictable after one iteration
    if(!is_steady(annotation, base_delta, has_loops, &analysis->deltas)) {
        return;
    }

    analysis->run_body = has_loops;
    analysis->step = base_delta;
    analysis->elidable = true;
}

static void analyze_impl(Annotation *annotation) {
    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        if(op.type == AN_LOOP) {
            analyze_impl(op.loop);
        }
    }

    LoopAnalysis *analysis = malloc(sizeof(*analysis));

    *analysis = (LoopAnalysis) {
        .deltas = block_init()
    };

    annotation->analysis = analysis;
    analyze_loop(annotation, analysis);
}

void analyze(Annotation *annotation) {
    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        if(op.type == AN_LOOP) {
            analyze_impl(op.loop);
        }
    }
}
