#include "ogg_opus.h"

#include <stdlib.h>
#include <string.h>

enum { HEADER = 27, FRAME_GRANULES = 960, MAX_PAGE = HEADER +
       OGG_OPUS_PACKETS_PER_PAGE * (1 + OGG_OPUS_PACKET_BYTES) };

static void put_le(uint8_t *p, uint64_t value, unsigned size)
{
    for (unsigned i = 0; i < size; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_le(const uint8_t *p, unsigned size)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) value |= (uint64_t)p[i] << (8 * i);
    return value;
}

static const uint32_t crc_nibble[16] = {
    0x00000000U, 0x04c11db7U, 0x09823b6eU, 0x0d4326d9U,
    0x130476dcU, 0x17c56b6bU, 0x1a864db2U, 0x1e475005U,
    0x2608edb8U, 0x22c9f00fU, 0x2f8ad6d6U, 0x2b4bcb61U,
    0x350c9b64U, 0x31cd86d3U, 0x3c8ea00aU, 0x384fbdbdU,
};

static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t size)
{
    while (size--) {
        crc ^= (uint32_t)*p++ << 24;
        crc = (crc << 4) ^ crc_nibble[crc >> 28];
        crc = (crc << 4) ^ crc_nibble[crc >> 28];
    }
    return crc;
}

static bool write_page(ogg_opus_t *ogg, uint8_t flags, uint64_t granule,
                       const uint8_t *data, size_t packets, size_t packet_bytes)
{
    uint8_t header[HEADER + OGG_OPUS_PACKETS_PER_PAGE] = {'O', 'g', 'g', 'S'};
    header[5] = flags;
    put_le(header + 6, granule, 8);
    put_le(header + 14, ogg->serial, 4);
    put_le(header + 18, ogg->sequence, 4);
    header[26] = (uint8_t)packets;
    memset(header + HEADER, (int)packet_bytes, packets);
    size_t header_size = HEADER + packets;
    size_t payload_size = packets * packet_bytes;
    put_le(header + 22, crc_update(crc_update(0, header, header_size), data, payload_size), 4);
    if (fwrite(header, 1, header_size, ogg->file) != header_size ||
        fwrite(data, 1, payload_size, ogg->file) != payload_size) return false;
    ogg->bytes += header_size + payload_size;
    ++ogg->sequence;
    return true;
}

bool ogg_opus_open(ogg_opus_t *ogg, FILE *file, uint32_t serial, uint16_t preskip)
{
    memset(ogg, 0, sizeof(*ogg));
    ogg->file = file;
    ogg->serial = serial;
    uint8_t head[19] = {'O','p','u','s','H','e','a','d',1,1};
    put_le(head + 10, preskip, 2);
    put_le(head + 12, 16000, 4);
    static const uint8_t tags[] = {'O','p','u','s','T','a','g','s',8,0,0,0,
                                   'E','c','h','o','S','y','n','c',0,0,0,0};
    return write_page(ogg, 2, 0, head, 1, sizeof(head)) &&
           write_page(ogg, 0, 0, tags, 1, sizeof(tags));
}

bool ogg_opus_append(ogg_opus_t *ogg, const uint8_t packet[OGG_OPUS_PACKET_BYTES])
{
    /* Keep the last page buffered so EOS can carry the exact trimmed duration. */
    if (ogg->packets == OGG_OPUS_PACKETS_PER_PAGE) {
        if (!write_page(ogg, 0, ogg->granule, ogg->payload, ogg->packets, OGG_OPUS_PACKET_BYTES)) return false;
        ogg->packets = 0;
    }
    memcpy(ogg->payload + ogg->packets++ * OGG_OPUS_PACKET_BYTES, packet, OGG_OPUS_PACKET_BYTES);
    ogg->granule += FRAME_GRANULES;
    return true;
}

bool ogg_opus_finish(ogg_opus_t *ogg, uint64_t final_granule)
{
    return ogg->packets > 0 && final_granule <= ogg->granule &&
           final_granule > ogg->granule - ogg->packets * FRAME_GRANULES &&
           write_page(ogg, 4, final_granule, ogg->payload, ogg->packets, OGG_OPUS_PACKET_BYTES);
}

int ogg_opus_recover(FILE *file, long *truncate_at)
{
    uint8_t *page = malloc(MAX_PAGE);
    if (!page) return -1;
    uint32_t seq = 0, serial = 0;
    uint64_t granule = 0, preskip = 0;
    long last = -1, end = 0;
    size_t last_size = 0;
    bool valid_eos = false;
    rewind(file);
    for (;;) {
        if (fread(page, 1, HEADER, file) != HEADER || memcmp(page, "OggS\0", 5) != 0) break;
        size_t n = page[26], payload = 0;
        if (n == 0 || n > OGG_OPUS_PACKETS_PER_PAGE || fread(page + HEADER, 1, n, file) != n) break;
        bool sizes_ok = true;
        for (size_t i = 0; i < n; ++i) {
            payload += page[HEADER + i];
            if (seq >= 2 && page[HEADER + i] != OGG_OPUS_PACKET_BYTES) sizes_ok = false;
        }
        size_t size = HEADER + n + payload;
        if (!sizes_ok || size > MAX_PAGE || fread(page + HEADER + n, 1, payload, file) != payload) break;
        uint32_t expected = (uint32_t)get_le(page + 22, 4);
        memset(page + 22, 0, 4);
        if (crc_update(0, page, size) != expected || get_le(page + 18, 4) != seq) break;
        if (!seq) {
            if (n != 1 || payload != 19 || page[5] != 2 || memcmp(page + HEADER + n, "OpusHead", 8)) break;
            serial = (uint32_t)get_le(page + 14, 4);
            preskip = get_le(page + HEADER + n + 10, 2);
        } else if (get_le(page + 14, 4) != serial) break;
        if (seq == 1 && (n != 1 || payload < 16 || page[5] || memcmp(page + HEADER + n, "OpusTags", 8))) break;
        if (seq >= 2) {
            uint64_t next = get_le(page + 6, 8), max = granule + n * FRAME_GRANULES;
            if ((page[5] == 0 && next != max) ||
                (page[5] == 4 && (next <= granule || next > max || next <= preskip)) ||
                (page[5] != 0 && page[5] != 4)) break;
            granule = next;
            last = end;
            last_size = size;
            valid_eos = page[5] == 4;
        }
        end += (long)size;
        ++seq;
        if (valid_eos) break;
    }
    int ret = ferror(file) || seq < 2 ? -1 : 0;
    if (last >= 0 && !ferror(file)) {
        ret = 1;
        if (!valid_eos) {
            if (fseek(file, last, SEEK_SET) || fread(page, 1, last_size, file) != last_size) ret = -1;
            else {
                page[5] = 4;
                memset(page + 22, 0, 4);
                put_le(page + 22, crc_update(0, page, last_size), 4);
                if (fseek(file, last, SEEK_SET) || fwrite(page, 1, last_size, file) != last_size) ret = -1;
            }
        }
        *truncate_at = end;
    }
    free(page);
    return ret;
}
