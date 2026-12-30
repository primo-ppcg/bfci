#include <string.h>

#include "annotation.h"

Block block_init() {
    Block block = { .count = 0, .capacity = 8, .deltas = malloc(8 * sizeof(AnnotationDelta)) };
    return block;
}

void block_deinit(Block block) {
    free(block.deltas);
}

static size_t block_find(const Block *block, uint16_t offset) {
    size_t low = 0;
    size_t high = block->count;

    while(low < high) {
        size_t mid = low + (high - low) / 2;

        if(block->deltas[mid].offset < offset) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }

    return low;
}

void block_add(Block *block, uint16_t offset, int32_t delta) {
    size_t i = block_find(block, offset);

    if(i < block->count && block->deltas[i].offset == offset) {
        block->deltas[i].delta += delta;
        return;
    }

    if(block->count == block->capacity) {
        block->capacity += 8;
        block->deltas = realloc(block->deltas, block->capacity * sizeof(AnnotationDelta));
    }

    memmove(&block->deltas[i + 1], &block->deltas[i], (block->count - i) * sizeof(AnnotationDelta));
    block->deltas[i] = (AnnotationDelta) { .offset = offset, .delta = delta };
    block->count++;
}

int32_t block_get(const Block *block, uint16_t offset) {
    size_t i = block_find(block, offset);

    if(i < block->count && block->deltas[i].offset == offset) {
        return block->deltas[i].delta;
    }

    return 0;
}

Annotation *annotation_init() {
    Annotation *annotation = malloc(sizeof(*annotation));
    *annotation = (Annotation) {
        .count = 0,
        .capacity = 8,
        .ops = malloc(8 * sizeof(AnnotationOp)),
        .analysis = NULL
    };
    return annotation;
}

void annotation_deinit(Annotation *annotation) {
    for(size_t i = 0; i < annotation->count; i++) {
        AnnotationOp op = annotation->ops[i];

        switch(op.type) {
            case AN_BLOCK:
                block_deinit(op.block);
                break;

            case AN_LOOP:
                annotation_deinit(op.loop);
                break;

            case AN_PUTC:
            case AN_GETC:
                break;
        }
    }

    free(annotation->ops);

    if(annotation->analysis != NULL) {
        block_deinit(annotation->analysis->deltas);
        free(annotation->analysis);
    }

    free(annotation);
}

void annotation_append(Annotation *annotation, AnnotationOp op) {
    if(annotation->count + 1 > annotation->capacity) {
        annotation->capacity += 8;
        annotation->ops = realloc(annotation->ops, annotation->capacity * sizeof(AnnotationOp));
    }

    annotation->ops[annotation->count] = op;
    annotation->count++;
}

static Annotation *annotate_impl(const char *source, size_t srclen, size_t *i, size_t opening, AnnotationError *error) {
    Annotation *annotation = annotation_init();
    Block block = block_init();

    int16_t pointer = 0;
    int16_t block_start = 0;

    for(; *i < srclen; (*i)++) {
        switch(source[*i]) {
            case '>':
                pointer++;
                break;

            case '<':
                pointer--;
                break;

            case '+':
                block_add(&block, (uint16_t)(pointer - block_start), 1);
                break;

            case '-':
                block_add(&block, (uint16_t)(pointer - block_start), -1);
                break;

            case '[': {
                if(block.count > 0) {
                    AnnotationOp op = { .type = AN_BLOCK, .net_shift = (uint16_t)(pointer - block_start), .block = block };
                    annotation_append(annotation, op);
                    block = block_init();
                    block_start = pointer;
                }

                size_t opening = *i;
                (*i)++;
                Annotation *loop = annotate_impl(source, srclen, i, opening, error);
                if(loop == NULL) {
                    block_deinit(block);
                    annotation_deinit(annotation);
                    return NULL;
                }

                annotation->has_io |= loop->has_io;
                AnnotationOp op = { .type = AN_LOOP, .net_shift = (uint16_t)(pointer - block_start + loop->net_shift), .loop = loop };
                annotation_append(annotation, op);

                pointer = (int16_t)(pointer + loop->net_shift);
                block_start = pointer;
                break;
            }

            case ']': {
                if(opening == SIZE_MAX) {
                    *error = (AnnotationError) { .type = AN_ERROR_UNMATCHED_CLOSE, .position = *i };
                    block_deinit(block);
                    annotation_deinit(annotation);
                    return NULL;
                }

                if(block.count > 0) {
                    AnnotationOp op = { .type = AN_BLOCK, .net_shift = (uint16_t)(pointer - block_start), .block = block };
                    annotation_append(annotation, op);
                } else {
                    block_deinit(block);
                }

                annotation->net_shift = (uint16_t)pointer;
                return annotation;
            }

            case '.':
            case ',': {
                if(block.count > 0) {
                    AnnotationOp op = { .type = AN_BLOCK, .net_shift = (uint16_t)(pointer - block_start), .block = block };
                    annotation_append(annotation, op);
                    block = block_init();
                    block_start = pointer;
                }

                AnnotationOp op = {
                    .type = source[*i] == '.' ? AN_PUTC : AN_GETC,
                    .net_shift = (uint16_t)(pointer - block_start)
                };
                annotation_append(annotation, op);

                annotation->has_io = true;
                block_start = pointer;
                break;
            }

            default:
                break;
        }
    }

    if(opening != SIZE_MAX) {
        *error = (AnnotationError) { .type = AN_ERROR_UNMATCHED_OPEN, .position = opening };
        block_deinit(block);
        annotation_deinit(annotation);
        return NULL;
    }

    if(block.count > 0) {
        AnnotationOp op = { .type = AN_BLOCK, .net_shift = (uint16_t)(pointer - block_start), .block = block };
        annotation_append(annotation, op);
    } else {
        block_deinit(block);
    }

    annotation->net_shift = (uint16_t)pointer;
    return annotation;
}

Annotation *annotate(const char *source, size_t srclen, AnnotationError *error) {
    size_t i = 0;
    *error = (AnnotationError) { .type = AN_ERROR_NONE };
    return annotate_impl(source, srclen, &i, SIZE_MAX, error);
}
