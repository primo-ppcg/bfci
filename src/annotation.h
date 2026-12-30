#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef struct Annotation Annotation;

typedef struct {
    uint16_t offset;
    int32_t delta;
} AnnotationDelta;

typedef struct {
    size_t count;
    size_t capacity;
    AnnotationDelta *deltas;
} Block;

typedef enum {
    AN_BLOCK,
    AN_LOOP,
    AN_PUTC,
    AN_GETC
} AnnotationOpType;

typedef struct {
    AnnotationOpType type;
    uint16_t net_shift;
    union {
        Block block;
        Annotation *loop;
    };
} AnnotationOp;

typedef struct {
    bool elidable;
    bool run_body;      // has inner loops, so the first iteration is emitted
    uint8_t step;       // change to the control cell per iteration
    Block deltas;       // change to each other cell per remaining iteration
} LoopAnalysis;

struct Annotation {
    size_t count;
    size_t capacity;
    uint16_t net_shift;
    bool has_io;
    AnnotationOp *ops;
    LoopAnalysis *analysis;
};

typedef enum {
    AN_ERROR_NONE,
    AN_ERROR_UNMATCHED_OPEN,
    AN_ERROR_UNMATCHED_CLOSE
} AnnotationErrorType;

typedef struct {
    AnnotationErrorType type;
    size_t position;
} AnnotationError;

Block block_init();
void block_deinit(Block block);
void block_add(Block *block, uint16_t offset, int32_t delta);
int32_t block_get(const Block *block, uint16_t offset);

Annotation *annotation_init();
void annotation_deinit(Annotation *annotation);
void annotation_append(Annotation *annotation, AnnotationOp op);

Annotation *annotate(const char *source, size_t srclen, AnnotationError *error);
