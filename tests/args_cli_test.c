/* Command-line arguments: `args()[0]` is the interpreter, `args()[1]` the script
   path, and the rest are its arguments — the process's command line as it was.
   Everything after the script path is the script's, so `oby` is driven through
   the shell here: the harness itself runs tests without arguments. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIR    "build/args_cli"
#define SCRIPT DIR "/echo.oby"
#define DASH   "-dash.oby"
#define OUT    DIR "/out.txt"
#define RUNOUT DIR "/runout.txt"
#define ERR    DIR "/err.txt"
#define CODE   DIR "/code.txt"

static int fails = 0;

static void check(const char *what, int ok) {
    printf("%s: %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) fails++;
}

static int write_file(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    fputs(text, file);
    return fclose(file) == 0;
}

/* Read a whole file; NULL on failure. Caller frees. */
static char *read_all(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(file);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, file);
    fclose(file);
    buf[got] = '\0';
    return buf;
}

/* Run `command` (which must write its stdout to OUT) and compare the result. */
static void check_output(const char *what, const char *command, const char *want) {
    if (system(command) != 0) {
        check(what, 0);
        return;
    }
    char *got = read_all(OUT);
    int ok = got != NULL && strcmp(got, want) == 0;
    check(what, ok);
    if (!ok && got) printf("  got: %s", got);
    free(got);
}

/* Run `command` through the shell with its streams kept apart; returns the
   exit code (the shell writes `$?`, since `system` reports a wait status). */
static int run(const char *command) {
    char full[1024];
    snprintf(full, sizeof full,
             "%s > " RUNOUT " 2> " ERR "; echo $? > " CODE, command);
    if (system(full) != 0) return -1;
    char *text = read_all(CODE);
    int code = text ? atoi(text) : -1;
    free(text);
    return code;
}

int main(void) {
    check("scratch directory", system("mkdir -p " DIR) == 0);
    check("echo script written",
          write_file(SCRIPT, "print(\"${args().length}\\n\")\n"
        "for (i := 0; i < args().length; i += 1) {\n"
        "\tprint(\"${args()[i]}\\n\")\n"
        "}\n"));

    check_output("no arguments", "build/oby " SCRIPT " > " OUT,
                 "2\nbuild/oby\n" SCRIPT "\n");
    check_output("one argument", "build/oby " SCRIPT " one > " OUT,
                 "3\nbuild/oby\n" SCRIPT "\none\n");
    check_output("arguments are passed verbatim",
                 "build/oby " SCRIPT " alpha --level 3 -x > " OUT,
                 "6\nbuild/oby\n" SCRIPT "\nalpha\n--level\n3\n-x\n");
    check_output("a quoted argument survives",
                 "build/oby " SCRIPT " 'two words' > " OUT,
                 "3\nbuild/oby\n" SCRIPT "\ntwo words\n");

    check("-check accepts trailing arguments",
          system("build/oby -check " SCRIPT " alpha > /dev/null 2>&1") == 0);

    /* Streams and exit codes: help answers on stdout, an error reports on
       stderr and prints the usage there too. */
    check("the dash script is written", write_file(DIR "/" DASH,
          "print(\"dash ok\\n\")\n"));

    char *out, *err;

    check("-h exits 0", run("build/oby -h") == 0);
    out = read_all(RUNOUT);
    err = read_all(ERR);
    check("-h prints the usage on stdout", out && strstr(out, "usage:") != NULL);
    check("-h leaves stderr empty", err && err[0] == '\0');
    free(out);
    free(err);

    check("-v exits 0", run("build/oby --version") == 0);
    out = read_all(RUNOUT);
    check("-v prints the version on stdout", out && strstr(out, "oby ") == out);
    free(out);

    check("an unknown option fails", run("build/oby --bogus") == 1);
    out = read_all(RUNOUT);
    err = read_all(ERR);
    check("an unknown option says so on stderr", err && strstr(err, "unknown option"));
    check("an unknown option prints the usage on stderr",
          err && strstr(err, "usage:") != NULL);
    check("an unknown option writes nothing to stdout", out && out[0] == '\0');
    free(out);
    free(err);

    check("no script fails", run("build/oby") == 1);
    err = read_all(ERR);
    check("no script says so on stderr", err && strstr(err, "no script"));
    free(err);

    check("two modes fail",
          run("build/oby -check -printast " SCRIPT) == 1);
    err = read_all(ERR);
    check("two modes name both on stderr", err && strstr(err, "cannot be combined"));
    free(err);

    check("--lsp with a script fails", run("build/oby --lsp " SCRIPT) == 1);
    err = read_all(ERR);
    check("--lsp says why on stderr", err && strstr(err, "--lsp takes no script"));
    free(err);

    /* `--lsp` alone still reaches the server: a framed handshake, answered on
       stdout, exits 0 (the protocol itself is `tests/lsp_test.c`'s subject). */
    {
        const char *init =
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\","
            "\"params\":{\"capabilities\":{}}}";
        const char *done =
            "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}";
        const char *bye = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"shutdown\"}";
        char request[1024];
        snprintf(request, sizeof request,
                 "Content-Length: %u\r\n\r\n%s"
                 "Content-Length: %u\r\n\r\n%s"
                 "Content-Length: %u\r\n\r\n%s",
                 (unsigned)strlen(init), init, (unsigned)strlen(done), done,
                 (unsigned)strlen(bye), bye);
        check("the LSP request is written",
              write_file(DIR "/lsp_request.txt", request));
        check("--lsp answers the handshake",
              run("build/oby --lsp < " DIR "/lsp_request.txt") == 0);
        out = read_all(RUNOUT);
        check("--lsp answers with capabilities",
              out && strstr(out, "\"capabilities\"") != NULL);
        free(out);
    }

    /* `--` ends the options: a script whose name starts with a dash runs, and
       the raw `--` stays visible to `args()`. */
    check("a dash script runs after --",
          run("(cd " DIR " && ../../build/oby -- " DASH ")") == 0);
    out = read_all(RUNOUT);
    check("the dash script ran", out && strcmp(out, "dash ok\n") == 0);
    free(out);

    check("-- is visible to args()",
          run("build/oby -- " SCRIPT " one") == 0);
    out = read_all(RUNOUT);
    check("args() shows the raw --", out && strstr(out, "\n--\n") != NULL);
    free(out);

    check("-emit writes the source", run("build/oby -emit " SCRIPT) == 0);
    out = read_all(RUNOUT);
    check("-emit prints the script", out && strstr(out, "print(\"${args().length}"));
    free(out);

    /* `-printast-all` dumps every loaded unit, each under a header naming its
       file: the prelude first, the script last. */
    check("-printast-all prints every unit",
          run("build/oby -printast-all " SCRIPT) == 0);
    out = read_all(RUNOUT);
    check("-printast-all heads the prelude",
          out && strstr(out, "=== src/prelude/core.oby ===") != NULL);
    check("-printast-all heads the script",
          out && strstr(out, "=== " SCRIPT " ===") != NULL);
    free(out);

    /* Exit must stop the entire script even from a nested call, preserving
       buffered output without requiring an explicit flush or newline. */
    check("exit script written", write_file(DIR "/exit.oby",
          "stop := (int code) -> void {\n"
          "    print(\"before exit\")\n"
          "    exit(code)\n"
          "    print(\"unreachable\")\n"
          "}\n"
          "stop(37)\n"
          "print(\"also unreachable\")\n"));
    check("exit preserves a nonzero status", run("build/oby " DIR "/exit.oby") == 37);
    out = read_all(RUNOUT);
    err = read_all(ERR);
    check("exit flushes output and stops execution", out && strcmp(out, "before exit") == 0);
    check("exit leaves stderr empty", err && err[0] == '\0');
    free(out);
    free(err);
    check("zero exit script written", write_file(DIR "/exit.oby",
          "exit(0)\nprint(\"unreachable\")\n"));
    check("exit zero succeeds", run("build/oby " DIR "/exit.oby") == 0);
    out = read_all(RUNOUT);
    check("exit zero stops execution", out && out[0] == '\0');
    free(out);

    check("named exit script written", write_file(DIR "/exit.oby",
          "exitcode := io::ExitStatus::UNAVAILABLE\nexit(exitcode)\n"));
    check("unavailable exits with status 69", run("build/oby " DIR "/exit.oby") == 69);
    check("assertion script written", write_file(DIR "/exit.oby", "assert(0)\n"));
    check("assertion exits with status 70", run("build/oby " DIR "/exit.oby") == 70);
    out = read_all(RUNOUT);
    check("assertion prints its fallback message", out && strcmp(out, "Assertion failed\n") == 0);
    free(out);

    system("rm -rf " DIR);
    printf("%s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
