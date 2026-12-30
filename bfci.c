#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "src/analysis.h"
#include "src/annotation.h"
#include "src/compiler.h"
#include "src/lowering.h"

typedef enum {
    INTERPRET,
    EXECUTE,
    COMPILE
} OperationMode;

typedef struct {
    OperationMode mode;
    char *code;
    char *file;
    char *outfile;
} Arguments;

static struct option long_options[] = {
    { "interpret", no_argument, 0, 'i' },
    { "execute", no_argument, 0, 'x' },
    { "outfile", required_argument, 0, 'o' },
    { "code", required_argument, 0, 'c' },
    { "help", no_argument, 0, 'h' },
    { 0 }
};

static void display_usage(char *name) {
    fprintf(stderr, "Usage: %s [-ixo:] (-c <code> | <file>)\n", name);
}

static void display_help(char *name) {
    display_usage(name);
    fprintf(stderr,
        "\n"
        "A simple, small, optimizing compiling interpreter for the\n"
        "brainfuck programming language.\n"
        "\n"
        "Arguments:\n"
        "  file              a brainfuck script file to execute\n"
        "\n"
        "Options:\n"
        "  -c, --code=       a string of instructions to be executed\n"
        "                    if present, the file argument will be ignored\n"
        "  -i, --interpret   run as an interpreter (default)\n"
        "  -x, --execute     compile and execute from memory\n"
        "  -o, --outfile=    compile and write to file\n"
        "  -h, --help        display this message\n"
    );
}

static bool parse_args(int argc, char *argv[], Arguments *args) {
    int option_index = 0;
    int opt = 0;
    while((opt = getopt_long(argc, argv, "ixo:c:h", long_options, &option_index)) != -1) {
        if(opt == 0) {
            opt = long_options[option_index].val;
        }
        switch(opt) {
            case 'i':
                args->mode = INTERPRET;
                break;
            case 'x':
                args->mode = EXECUTE;
                break;
            case 'o':
                args->mode = COMPILE;
                args->outfile = optarg;
                break;
            case 'c':
                args->code = optarg;
                break;
            case 'h':
                display_help(argv[0]);
                return false;
            case '?':
                display_usage(argv[0]);
                return false;
        }
    }

    if(optind == argc - 1) {
        args->file = argv[optind];
    } else if(optind < argc - 1) {
        display_usage(argv[0]);
        return false;
    }

    return true;
}

int main(int argc, char *argv[]) {
    Arguments args = { .mode = INTERPRET, .code = NULL, .file = NULL, .outfile = NULL };
    if(!parse_args(argc, argv, &args)) {
        return 1;
    }

    const char *source;
    size_t srclen;
    bool allocated = false;

    if(args.code != NULL) {
        source = args.code;
        srclen = strlen(source);
    } else if(args.file != NULL) {
        FILE *fp = fopen(args.file, "rb");
        if(fp == NULL) {
            perror(args.file);
            return 1;
        }

        if(fseek(fp, 0, SEEK_END) != 0) {
            perror(args.file);
            fclose(fp);
            return 1;
        }

        long size = ftell(fp);
        if(size < 0) {
            perror(args.file);
            fclose(fp);
            return 1;
        }

        rewind(fp);

        char *buffer = malloc((size_t)size + 1);
        if(buffer == NULL) {
            perror("malloc");
            fclose(fp);
            return 1;
        }

        size_t read = fread(buffer, 1, (size_t)size, fp);
        if(read != (size_t)size) {
            fprintf(stderr, "Failed to read %s\n", args.file);
            free(buffer);
            fclose(fp);
            return 1;
        }

        fclose(fp);

        source = buffer;
        srclen = read;
        allocated = true;
    } else {
        display_usage(argv[0]);
        return 1;
    }

    AnnotationError error;
    Annotation *annotation = annotate(source, srclen, &error);

    if(allocated) {
        free((void *)source);
    }

    if(annotation == NULL) {
        switch(error.type) {
            case AN_ERROR_UNMATCHED_OPEN:
                fprintf(stderr, "Unmatched `[` in source at position %zu\n", error.position);
                break;

            case AN_ERROR_UNMATCHED_CLOSE:
                fprintf(stderr, "Unmatched `]` in source at position %zu\n", error.position);
                break;

            default:
                fprintf(stderr, "Annotation failed\n");
                break;
        }

        return 1;
    }

    analyze(annotation);
    Program program = lower(annotation);
    annotation_deinit(annotation);

#ifdef DEBUG
    static const char *OP_NAMES[] = {
        "jre",
        "jrne",
        "jra",
        "add",
        "set",
        "cpy",
        "mul",
        "putc",
        "getc",
        "end"
    };

    for(size_t j = 0; j < program.length; j++) {
        VmCommand cmd = program.commands[j];
        printf("(%s %d %d %d)\n", OP_NAMES[cmd.op], (int8_t)cmd.value, (int16_t)cmd.shift, (int32_t)cmd.jump);
    }
    printf("length: %zu\n", program.length);
#endif

    switch(args.mode) {
        case INTERPRET:
            vm_run(program.commands);
            break;
        case EXECUTE: {
            ByteCode bytecode = compile(program);
            void *execmem = mmap(NULL, bytecode.length * sizeof(uint8_t), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if(execmem == MAP_FAILED) {
                bytecode_deinit(bytecode);
                program_deinit(program);
                perror("mmap");
                return 1;
            }
            memcpy(execmem, bytecode.ops, bytecode.length * sizeof(uint8_t));
            ((void(*)(void))execmem)();
            munmap(execmem, bytecode.length * sizeof(uint8_t));
            bytecode_deinit(bytecode);
            break;
        }
        case COMPILE: {
            ByteCode bytecode = compile(program);
            if(!write_executable(bytecode, args.outfile)) {
                bytecode_deinit(bytecode);
                program_deinit(program);
                perror(args.outfile);
                return 1;
            }
            bytecode_deinit(bytecode);
            break;
        }
    }

    program_deinit(program);
    return 0;
}
