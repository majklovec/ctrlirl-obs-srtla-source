/* Unit tests for ring_buffer (§8) and basic audio_controller smoke tests */
#include "../src/ring_buffer.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void test_ring_buffer_create_destroy(void)
{
    ring_buffer_t *rb = ring_buffer_create(1024, 1);
    assert(rb != NULL);
    ring_buffer_destroy(rb);
    printf("✓ test_ring_buffer_create_destroy\n");
}

static void test_ring_buffer_write_read(void)
{
    ring_buffer_t *rb = ring_buffer_create(1024, 1);
    assert(rb != NULL);

    const char *msg = "Hello, ring buffer!";
    size_t len = strlen(msg);
    
    size_t written = ring_buffer_write(rb, msg, len);
    assert(written == len);

    char buf[128] = {0};
    size_t read = ring_buffer_read(rb, buf, len, 100);
    assert(read == len);
    assert(strncmp(buf, msg, len) == 0);

    ring_buffer_destroy(rb);
    printf("✓ test_ring_buffer_write_read\n");
}

static void test_ring_buffer_stats(void)
{
    ring_buffer_t *rb = ring_buffer_create(512, 1);
    assert(rb != NULL);

    ring_buffer_stats_t stats;
    ring_buffer_get_stats(rb, &stats);
    assert(stats.bytes_written == 0);
    assert(stats.bytes_dropped == 0);

    char data[256];
    memset(data, 'A', sizeof(data));
    ring_buffer_write(rb, data, sizeof(data));

    ring_buffer_get_stats(rb, &stats);
    assert(stats.bytes_written == sizeof(data));

    ring_buffer_destroy(rb);
    printf("✓ test_ring_buffer_stats\n");
}

static void test_ring_buffer_drop_oldest(void)
{
    ring_buffer_t *rb = ring_buffer_create(256, 1); /* small buffer */
    assert(rb != NULL);

    /* Fill buffer */
    char data[200];
    memset(data, 'X', sizeof(data));
    ring_buffer_write(rb, data, sizeof(data));

    ring_buffer_stats_t stats;
    ring_buffer_get_stats(rb, &stats);
    assert(stats.bytes_written == sizeof(data));

    /* Write more to force eviction */
    memset(data, 'Y', sizeof(data));
    ring_buffer_write(rb, data, sizeof(data));

    ring_buffer_get_stats(rb, &stats);
    assert(stats.bytes_dropped > 0);
    assert(stats.drop_events > 0);

    ring_buffer_destroy(rb);
    printf("✓ test_ring_buffer_drop_oldest\n");
}

static void test_ring_buffer_stop(void)
{
    ring_buffer_t *rb = ring_buffer_create(1024, 1);
    assert(rb != NULL);

    assert(!ring_buffer_stop_requested(rb));
    ring_buffer_request_stop(rb);
    assert(ring_buffer_stop_requested(rb));

    ring_buffer_clear_stop(rb);
    assert(!ring_buffer_stop_requested(rb));

    ring_buffer_destroy(rb);
    printf("✓ test_ring_buffer_stop\n");
}

int main(void)
{
    printf("Running ring buffer unit tests...\n");
    
    test_ring_buffer_create_destroy();
    test_ring_buffer_write_read();
    test_ring_buffer_stats();
    test_ring_buffer_drop_oldest();
    test_ring_buffer_stop();

    printf("\nAll ring buffer tests passed!\n");
    return 0;
}