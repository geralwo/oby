#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "core/array.h"
#include "native/io.h"
#include "native/native.h"

enum { WORKERS = 6, WRITES = 160, LARGE = 80 };
typedef struct {
    uint32_t worker, sequence, part, magic;
    unsigned char payload[112];
} Record;
_Static_assert(sizeof(Record) == 128, "fixed output record");
static pthread_barrier_t barrier;
static int write_id;

static unsigned parts(unsigned sequence) { return sequence % 11 == 0 ? LARGE : 1; }
static void *writer(void *argument) {
    unsigned worker = *(unsigned *)argument;
    Record records[LARGE];
    pthread_barrier_wait(&barrier);
    for (unsigned sequence = 0; sequence < WRITES; sequence++) {
        unsigned count = parts(sequence);
        for (unsigned part = 0; part < count; part++) {
            records[part] = (Record){.worker = worker, .sequence = sequence, .part = part, .magic = 0xDECAFBAD};
            memset(records[part].payload, (int)(worker + sequence + part), sizeof records[part].payload);
        }
        if (sequence % 7 == 0 && count == 1) {
            Array bytes;
            array_init(&bytes, 1);
            bytes.buffer = records;
            bytes.capacity = sizeof(Record);
            array_set_length(&bytes, sizeof(Record));
            struct { int32_t fd; Array *bytes; int32_t count; } input = {STDOUT_FILENO, &bytes, sizeof(Record)};
            /* VM native results overwrite the argument block in place. */
            native_call(write_id, &input, &input.fd);
            assert(input.fd == sizeof(Record));
        } else {
            io_out_write((const char *)records, count * sizeof(Record));
        }
        if (sequence % 5 == 0) io_out_flush();
    }
    return NULL;
}

int main(void) {
    native_register_std();
    write_id = native_find("write");
    assert(write_id >= 0);
    io_out_flush();
    FILE *capture = tmpfile();
    assert(capture);
    int saved = dup(STDOUT_FILENO);
    assert(saved >= 0 && dup2(fileno(capture), STDOUT_FILENO) >= 0);
    assert(pthread_barrier_init(&barrier, NULL, WORKERS) == 0);
    pthread_t workers[WORKERS];
    unsigned ids[WORKERS];
    for (unsigned i = 0; i < WORKERS; i++) {
        ids[i] = i;
        assert(pthread_create(&workers[i], NULL, writer, &ids[i]) == 0);
    }
    for (unsigned i = 0; i < WORKERS; i++) assert(pthread_join(workers[i], NULL) == 0);
    pthread_barrier_destroy(&barrier);
    io_out_flush();
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);
    rewind(capture);
    unsigned seen[WORKERS][WRITES] = {{0}};
    Record record;
    while (fread(&record, 1, sizeof record, capture) == sizeof record) {
        assert(record.magic == 0xDECAFBAD && record.worker < WORKERS && record.sequence < WRITES);
        assert(record.part == seen[record.worker][record.sequence]++);
        for (size_t i = 0; i < sizeof record.payload; i++)
            assert(record.payload[i] == (unsigned char)(record.worker + record.sequence + record.part));
        /* Large calls must remain contiguous even across direct/buffered writes. */
        if (record.part + 1 < parts(record.sequence)) {
            long next = ftell(capture);
            Record following;
            assert(fread(&following, 1, sizeof following, capture) == sizeof following);
            assert(following.worker == record.worker && following.sequence == record.sequence);
            assert(fseek(capture, next, SEEK_SET) == 0);
        }
    }
    assert(feof(capture) && !ferror(capture));
    for (unsigned i = 0; i < WORKERS; i++)
        for (unsigned j = 0; j < WRITES; j++) assert(seen[i][j] == parts(j));
    fclose(capture);
    puts("concurrent buffered output, direct writes and flushes preserve complete records");
    return 0;
}
