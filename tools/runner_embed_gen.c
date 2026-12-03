/* Build-only binary resource generator; no runtime/compiler dependency. */
#include <stdio.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: runner_embed_gen <runner> <output.c>\n"); return 1; }
    FILE *input = fopen(argv[1], "rb");
    if (!input) { perror(argv[1]); return 1; }
    FILE *output = fopen(argv[2], "wb");
    if (!output) { perror(argv[2]); fclose(input); return 1; }
    fputs("/* Generated from the runtime-only runner. Do not edit. */\n"
          "#include \"host/embedded_runner.h\"\n"
          "const unsigned char oby_embedded_runner[] = {\n", output);
    size_t count = 0;
    int c;
    while ((c = fgetc(input)) != EOF) {
        if (count % 16 == 0) fputs("    ", output);
        fprintf(output, "0x%02x,", (unsigned)c);
        count++;
        if (count % 16 == 0) fputc('\n', output);
    }
    fputs("\n};\nconst size_t oby_embedded_runner_size = sizeof oby_embedded_runner;\n", output);
    int failed = ferror(input) || ferror(output) || count == 0;
    if (fclose(input)) failed = 1;
    if (fclose(output)) failed = 1;
    if (failed) { remove(argv[2]); fprintf(stderr, "failed to embed runtime runner\n"); }
    return failed;
}
