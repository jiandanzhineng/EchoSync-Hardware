#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

enum { OGG_OPUS_PACKET_BYTES = 80, OGG_OPUS_PACKETS_PER_PAGE = 50 };

typedef struct {
    FILE *file;
    uint32_t serial, sequence;
    uint64_t granule, bytes;
    size_t packets;
    uint8_t payload[OGG_OPUS_PACKET_BYTES * OGG_OPUS_PACKETS_PER_PAGE];
} ogg_opus_t;

bool ogg_opus_open(ogg_opus_t *ogg, FILE *file, uint32_t serial, uint16_t preskip);
bool ogg_opus_append(ogg_opus_t *ogg, const uint8_t packet[OGG_OPUS_PACKET_BYTES]);
bool ogg_opus_finish(ogg_opus_t *ogg, uint64_t final_granule);
/* Recover this writer's complete pages. Returns -1 on failure, 0 for header-only,
 * and 1 on success and sets truncate_at to the end of the last valid page. */
int ogg_opus_recover(FILE *file, long *truncate_at);
