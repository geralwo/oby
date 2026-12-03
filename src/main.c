#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>

#include "cli.h"
#include "host/embedded_runner.h"
#include "util.h"
#include "core/alloc_stats.h"
#include "core/bundle.h"
#include "core/os.h"
#include "core/stack.h"
#include "core/version.h"
#include "compiler/ast_emit.h"
#include "compiler/ast_printer.h"
#include "compiler/frontend.h"
#include "backend/bytecode.h"
#include "lsp/server.h"
#include "native/input.h"
#include "native/native.h"
#include "native/project.h"
#include "native/source.h"
#include "native/image.h"
#include "bytecode/disasm.h"
#include "bytecode/image.h"
#include "vm/vm.h"

/* Compilation owns and releases all frontend state on the compiler stack.
   Only a self-contained bytecode artifact crosses back to the caller. */
typedef struct {
    const char *label;
    char *source;
    CliMode mode;
    NativeCatalog natives;
    BytecodeProgram *program;
    int status;
    NativeProject *project;
} CompileJob;

static void compile_job(void *raw) {
    CompileJob *job = raw;
    Frontend frontend;
    frontend_init(&frontend);
    frontend.natives = job->natives;
    bool ok = job->mode == CLI_MODE_EMIT
        ? frontend_parse(&frontend, job->label, job->source)
        : frontend_run(&frontend, job->label, job->source);
    if (ok) {
        if (job->mode == CLI_MODE_EMIT) fputs(ast_emit(&frontend.arena, frontend.program), stdout);
        else if (job->mode == CLI_MODE_PRINT_AST) print_ast(frontend.program, 0);
        else if (job->mode == CLI_MODE_PRINT_AST_ALL) print_ast_units(frontend.sema.programs);
        else if (job->mode != CLI_MODE_CHECK) {
            job->program = bytecode_generate(&frontend.sema, &frontend.arena);
            ok = job->program != NULL;
            if (ok) {
                char error[2048] = {0};
                ok = native_source_attach(job->project, &frontend.sema, job->program->imports, error, sizeof error);
                if (!ok) {
                    diag_error(&frontend.diag, (Token){0}, "%s", error);
                    bytecode_program_free(job->program); job->program = NULL;
                }
            }
        }
    }
    diag_summary(&frontend.diag);
    job->status = ok ? 0 : 1;
    frontend_free(&frontend);
}

static int prepare_file(const char *path, CliMode mode, NativeProject *project, BytecodeProgram **program) {
    *program = NULL;
    char *source = read_file(path);
    if (!source) { fprintf(stderr, "error: cannot read '%s'\n", path); return 1; }
    CompileJob job = {path, source, mode, native_project_catalog(project), NULL, 0, project};
    stack_run(strlen(source), compile_job, &job);
    *program = job.program;
    char error[2048];
    if (*program && !native_project_attach(project, (*program)->imports, error, sizeof error)) {
        fprintf(stderr, "error: %s\n", error);
        bytecode_program_free(*program); *program = NULL; return 1;
    }
    return job.status;
}

static int compile_file(const char *path, CliMode mode, const char *override) {
    char error[2048];
    NativeProject *project = native_project_read(path, override, error, sizeof error);
    if (!project) { fprintf(stderr, "error: %s\n", error); return 1; }
    BytecodeProgram *program;
    int status = prepare_file(path, mode, project, &program);
    if (program) {
        if (mode == CLI_MODE_DISASM) {
            for (size_t i = 0; i < array_length(program->functions); i++)
                disasm_function(stdout, *(Function **)array_get(program->functions, i));
        } else if (mode == CLI_MODE_RUN) {
            /* Application execution and native calls stay on the caller/main thread. */
            if (!native_project_load(project, program->imports, error, sizeof error)) {
                fprintf(stderr, "error: %s\n", error); status = 1;
            } else {
                VM vm;
                vm_init(&vm, program->global_size, native_project_host(project));
                alloc_stats_reset();
                status = vm_run(&vm, program->main);
                alloc_stats_dump();
                vm_free(&vm);
            }
        }
        bytecode_program_free(program);
    }
    native_project_free(project);
    return status;
}

static unsigned char *compile_image(const char *entry, const char *output,
    const char *override, size_t *length) {
    char error[2048];
    NativeProject *project = native_project_read(entry, override, error, sizeof error);
    if (!project) { fprintf(stderr, "error: %s\n", error); return NULL; }
    BytecodeProgram *program;
    if (prepare_file(entry, CLI_MODE_COMPILE, project, &program)) { native_project_free(project); return NULL; }
    unsigned char *image = image_write((Function **)array_data(program->functions),
        array_length(program->functions), 0, program->global_size, length);
    if (image && !native_project_deploy(project, program->imports, output, error, sizeof error)) {
        fprintf(stderr, "error: %s\n", error); free(image); image = NULL;
    }
    bytecode_program_free(program);
    native_project_free(project);
    if (!image) fprintf(stderr, "error: cannot create artifact for '%s'\n", entry);
    return image;
}

static int image_command(const char *entry, const char *output, const char *project) {
    size_t length;
    unsigned char *image = compile_image(entry, output, project, &length);
    if (!image) return 1;
    FILE *file = fopen(output, "wb");
    bool ok = file != NULL;
    if (ok) { ok = fwrite(image, 1, length, file) == length; if (fclose(file)) ok = false; }
    free(image);
    if (!ok) { fprintf(stderr, "error: cannot write '%s'\n", output); if (file) remove(output); return 1; }
    return 0;
}

static int bundle_command(const char *entry, const char *output, const char *project) {
    const unsigned char *runner_bytes = oby_embedded_runner;
    size_t runner_length = oby_embedded_runner_size;
    unsigned char *external_runner = NULL;
    const char *configured = getenv("OBY_RUNNER");
    if (configured && *configured) {
        external_runner = read_file_sized(configured, &runner_length);
        if (!external_runner) {
            fprintf(stderr, "error: cannot read runner override '%s'\n", configured); return 1;
        }
        runner_bytes = external_runner;
    }
    if (runner_length < 4 || memcmp(runner_bytes, "\177ELF", 4)) {
        fprintf(stderr, "error: runner template is not an ELF executable\n");
        free(external_runner); return 1;
    }
    size_t image_length;
    unsigned char *image = compile_image(entry, output, project, &image_length);
    if (!image) { free(external_runner); return 1; }
    FILE *out = fopen(output, "wb");
    bool ok = out != NULL;
    if (ok) {
        ok = fwrite(runner_bytes, 1, runner_length, out) == runner_length &&
            fwrite(image, 1, image_length, out) == image_length &&
            bundle_write_footer(out, image_length, OBY_BUNDLE_TYPE_IMAGE);
        if (fclose(out)) ok = false;
    }
    free(external_runner); free(image);
    if (!ok) { fprintf(stderr, "error: cannot write '%s'\n", output); if (out) remove(output); return 1; }
    if (chmod(output, 0755)) fprintf(stderr, "warning: cannot make '%s' executable\n", output);
    printf("%s: %zu bytes (runner %zu, image %zu)\n", output,
        runner_length + image_length + OBY_BUNDLE_FOOTER_SIZE, runner_length, image_length);
    return 0;
}

static int run_bytecode_file(const char *path, const char *project) {
    size_t length = 0;
    unsigned char *bytes = read_file_sized(path, &length);
    if (!bytes) { fprintf(stderr, "error: cannot read bytecode '%s'\n", path); return 1; }
    int status = native_run_image(bytes, length, path, project);
    free(bytes);
    input_shutdown();
    if (status < 0) { fprintf(stderr, "error: invalid or incompatible bytecode artifact\n"); return 1; }
    return status;
}

int main(int argc, char *argv[]) {
    /* The command line as the process saw it, for `args()`: how this binary was
       invoked — the interpreter, or the executable itself when bundled — then
       the script (if any) and its arguments. Nothing here interprets them. */
    os_args_init(argc, argv);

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
            return lsp_server_run_project(stdin, stdout, opts.project);

        case CLI_MODE_RUN_BYTECODE:
            return run_bytecode_file(opts.input, opts.project);

        case CLI_MODE_COMPILE:
            return image_command(opts.input, opts.output, opts.project);

        case CLI_MODE_BUNDLE:
            return bundle_command(opts.input, opts.output, opts.project);

        /* `-check`, `-printast`, `-printast-all`, `-emit` and `-disasm` stop
           after their stage; the default mode runs the compiled bytecode. */
        case CLI_MODE_RUN:
        case CLI_MODE_CHECK:
        case CLI_MODE_PRINT_AST:
        case CLI_MODE_PRINT_AST_ALL:
        case CLI_MODE_EMIT:
        case CLI_MODE_DISASM:
            break;
    }

    int status = compile_file(opts.input, opts.mode, opts.project);
    /* The script may have read keys; the text buffer is ours to release. */
    input_shutdown();
    return status;
}
