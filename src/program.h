#pragma once

#include "vm.h"

typedef struct {
    size_t length;
    size_t capacity;
    VmCommand *commands;
} Program;

Program program_init();
void program_deinit(Program program);

void program_append(Program *program, VmCommand command);

