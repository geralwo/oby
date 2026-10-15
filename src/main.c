#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>

#include "cli.h"
#include "util.h"
#include "core/alloc_stats.h"
#include "core/bundle.h"
#include "core/os.h"
#include "core/stack.h"
#include "core/version.h"
#include "compiler/ast_emit.h"
#include "compiler/ast_printer.h"
#include "compiler/frontend.h"
#include "compiler/codegen.h"
#include "lsp/server.h"
#include "native/input.h"
#include "vm/image.h"
#include "vm/vm.h"

/* Compile an in-memory source buffer and do what `mode` asks of it: run the
   result, or stop after the frontend with the tree, the written source or
   nothing. Takes ownership of `source`. Returns the process status.

   `-emit` reads the tree the parser built, before checking annotates and
   rewrites it (`i += 1` stays a compound assignment); every other mode wants
   the checked program. */
static int compile_source(const char *label, char *source, CliMode mode) {
    Frontend fe;
    frontend_init(&fe);

    bool ok;
    if (mode == CLI_MODE_EMIT) {
        ok = frontend_parse(&fe, label, source);
        if (ok) fputs(ast_emit(&fe.arena, fe.program), stdout);
    } else {
        ok = frontend_run(&fe, label, source);
        if (ok && mode == CLI_MODE_PRINT_AST) print_ast(fe.program, 0);
        if (ok && mode == CLI_MODE_PRINT_AST_ALL) print_ast_units(fe.sema.programs);
    }
    diag_summary(&fe.diag);

    int status = 0;
    if (!ok) {
        status = 1;
    } else if (mode == CLI_MODE_RUN) {
        CompiledProgram *prog = codegen_run(&fe.sema, &fe.arena);
        VM vm;
        vm_init(&vm, prog->global_size);
        alloc_stats_reset();
        status = vm_run(&vm, prog->main);
        alloc_stats_dump();
        vm_free(&vm);
        compiled_program_free(prog);
    }

    frontend_free(&fe);
    return status;
}

/* The compile job, on the stack `stack_run` sizes from the source: parsing,
   checking and codegen all recurse with the input's nesting. */
typedef struct {
    const char *label;
    char *source;
    CliMode mode;
    int status;
} CompileJob;

static void compile_job(void *raw) {
    CompileJob *job = (CompileJob *)raw;
    job->status = compile_source(job->label, job->source, job->mode);
}

/* Read `path` and compile it. Returns the process status. */
static int compile_file(const char *path, CliMode mode) {
    char *source = read_file(path);
    if (!source) {
        fprintf(stderr, "error: cannot read '%s'\n", path);
        return 1;
    }
    CompileJob job = { path, source, mode, 0 };
    stack_run(strlen(source), compile_job, &job);
    return job.status;
}

/* Write `output` as a standalone executable: a copy of this binary, a bytecode
   image of `entry` (prelude and imports included), and the footer. Nothing
   but `oby` itself is needed at bundle time; the artifact carries the compiler
   so that it needs no toolchain and no files. The pipeline runs on the stack
   `stack_run` sizes from the source; the caller owns the file buffers. */
static int bundle_build(const unsigned char *self_bytes, size_t self_len,
                        const char *entry, char *source, const char *output) {
    Frontend fe;
    frontend_init(&fe);
    bool checked = frontend_run(&fe, entry, source);
    diag_summary(&fe.diag);
    if (!checked) {
        frontend_free(&fe);
        return 1;
    }

    CompiledProgram *prog = codegen_run(&fe.sema, &fe.arena);
    Function **functions = (Function **)array_data(prog->functions);
    size_t count = array_length(prog->functions);
    size_t entry_index = count;
    for (size_t i = 0; i < count; i++) {
        if (functions[i] == prog->main) {
            entry_index = i;
            break;
        }
    }
    if (entry_index == count) {
        fprintf(stderr, "error: internal: the entry function is missing\n");
        compiled_program_free(prog);
        frontend_free(&fe);
        return 1;
    }

    size_t image_len = 0;
    unsigned char *image = image_write(functions, count, entry_index,
                                       prog->global_size, &image_len);
    compiled_program_free(prog);
    frontend_free(&fe);

    if (!image) {
        fprintf(stderr, "error: cannot serialize '%s'\n", entry);
        return 1;
    }

    FILE *out = fopen(output, "wb");
    bool ok = out != NULL;
    if (ok) {
        ok = fwrite(self_bytes, 1, self_len, out) == self_len &&
             fwrite(image, 1, image_len, out) == image_len &&
             bundle_write_footer(out, image_len, OBY_BUNDLE_TYPE_IMAGE);
        if (fclose(out) != 0) ok = false;
    }
    free(image);

    if (!ok) {
        fprintf(stderr, "error: cannot write '%s'\n", output);
        remove(output);
        return 1;
    }

    if (chmod(output, 0755) != 0)
        fprintf(stderr, "warning: cannot make '%s' executable\n", output);
    printf("%s: %zu bytes (oby %zu, image %zu)\n", output,
           self_len + image_len + OBY_BUNDLE_FOOTER_SIZE, self_len, image_len);
    return 0;
}

typedef struct {
    const unsigned char *self_bytes;
    size_t self_len;
    const char *entry;
    char *source;
    const char *output;
    int status;
} BundleJob;

static void bundle_job(void *raw) {
    BundleJob *job = (BundleJob *)raw;
    job->status = bundle_build(job->self_bytes, job->self_len, job->entry,
                               job->source, job->output);
}

static int bundle_command(const char *argv0, const char *entry, const char *output) {
    char self[4096];
    if (!os_get_executable_path(argv0, self, sizeof self)) {
        fprintf(stderr, "error: cannot find this binary's own path\n");
        return 1;
    }
    size_t self_len = 0;
    unsigned char *self_bytes = read_file_sized(self, &self_len);
    if (!self_bytes) {
        fprintf(stderr, "error: cannot read '%s'\n", self);
        return 1;
    }

    char *source = read_file(entry);
    if (!source) {
        fprintf(stderr, "error: cannot read '%s'\n", entry);
        free(self_bytes);
        return 1;
    }

    BundleJob job = { self_bytes, self_len, entry, source, output, 0 };
    stack_run(strlen(source), bundle_job, &job);
    free(self_bytes);
    return job.status;
}

/* Run the payload of a bundled bytecode image. */
static int run_image_payload(FILE *file, const BundleFooter *footer) {
    unsigned char *payload = bundle_read_payload(file, footer);
    if (!payload) {
        fprintf(stderr, "error: cannot read the bundle payload\n");
        return 1;
    }
    int status = image_run(payload, (size_t)footer->payload_len);
    free(payload);
    if (status < 0) {
        fprintf(stderr,
                "error: cannot load the bundle image; was it built by a different\n"
                "       build of oby?\n");
        return 1;
    }
    return status;
}

/* A bundled binary carries its own script: when this executable has a payload,
   run it and report the status through `*status`. False means there is no
   bundle and the command line applies. */
static bool try_run_bundle(const char *argv0, int *status) {
    char path[4096];
    if (!os_get_executable_path(argv0, path, sizeof path)) return false;

    FILE *file = fopen(path, "rb");
    if (!file) return false;

    BundleFooter footer;
    bool bundled = bundle_read_footer(file, &footer);
    if (bundled) {
        if (footer.payload_type == OBY_BUNDLE_TYPE_IMAGE) {
            *status = run_image_payload(file, &footer);
        } else {
            fprintf(stderr, "error: unknown bundle payload type %u\n",
                    footer.payload_type);
            *status = 1;
        }
    }

    fclose(file);
    return bundled;
}

int main(int argc, char *argv[]) {
    /* The command line as the process saw it, for `args()`: how this binary was
       invoked — the interpreter, or the executable itself when bundled — then
       the script (if any) and its arguments. Nothing here interprets them. */
    os_args_init(argc, argv);

    int bundle_status = 0;
    if (try_run_bundle(argv[0], &bundle_status)) {
        input_shutdown();
        return bundle_status;
    }

    CliOptions opts;
    switch (cli_parse(argc, argv, &opts)) {
        case CLI_PARSE_HELP:
            cli_usage(stdout, argv[0]);
            return 0;
        case CLI_PARSE_VERSION:
            printf("oby %s\n", oby_version_str);
            return 0;
        case CLI_PARSE_ERROR:
            cli_usage(stderr, argv[0]);
            return 1;
        case CLI_PARSE_OK:
            break;
    }

    switch (opts.mode) {
        /* `--lsp` is a mode, not a compile: framed messages in on stdin,
           framed messages out on stdout, no script involved. */
        case CLI_MODE_LSP:
            return lsp_server_run(stdin, stdout);

        case CLI_MODE_BUNDLE:
            return bundle_command(argv[0], opts.input, opts.output);

        /* `-check`, `-printast`, `-printast-all` and `-emit` stop after the
           frontend; the default mode runs the compiled bytecode. */
        case CLI_MODE_RUN:
        case CLI_MODE_CHECK:
        case CLI_MODE_PRINT_AST:
        case CLI_MODE_PRINT_AST_ALL:
        case CLI_MODE_EMIT:
            break;
    }

    int status = compile_file(opts.input, opts.mode);
    /* The script may have read keys; the text buffer is ours to release. */
    input_shutdown();
    return status;
}
