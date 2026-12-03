typedef struct { double values[600]; } LargeScratch;
static int calls;
const char *large_scratch_probe(LargeScratch value, const char *text) {
    calls++; return value.values[599] == 42 ? text : (const char *)0;
}
int large_scratch_calls(void) { return calls; }
