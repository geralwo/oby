#define main oby_cli_main
#include "../src/main.c"
#undef main
#include <pthread.h>
static pthread_t application_thread;
static bool observed;
static void check_thread(void *args, void *result) {
    (void)args; (void)result;
    observed = pthread_equal(application_thread, pthread_self()) != 0;
}
int main(void) {
    application_thread = pthread_self();
    native_add("test_application_thread", check_thread, "() -> void");
    const char *path = "build/main-thread-test.oby";
    FILE *file = fopen(path, "wb");
    if (!file) return 1;
    fputs("check := extern test_application_thread() -> void\ncheck()\n", file);
    fclose(file);
    char *args[] = {"oby", (char *)path, NULL};
    int status = oby_cli_main(2, args);
    remove(path);
    if (status || !observed) return 1;
    puts("source execution calls natives on the application main thread");
    return 0;
}
