/* Stub for srtla_rec integration - to be completed with full implementation */
#pragma once

extern "C" {
#include "ring_buffer.h"
}

typedef struct srtla_rec_handle srtla_rec_handle;

/* Start srtla_rec, writing reassembled SRT payload into output_buffer.
 * Returns opaque handle on success, NULL on failure. */
srtla_rec_handle *srtla_rec_start_with_buffer(uint16_t srtla_port, ring_buffer_t *output_buffer);

/* Stop srtla_rec and free resources. */
void srtla_rec_stop(srtla_rec_handle *handle);