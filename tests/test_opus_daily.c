/* Compile with ogg_opus.c; exercises container finalization/recovery and routing. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ogg_opus.h"
#include "recording_day.h"

static void check_day(const char *file, const char *expected)
{
    char day[11];
    recording_day(file, day);
    assert(strcmp(day, expected) == 0);
}

int main(void)
{
    check_day("REC_20261208_235959.opus", "2026-12-08");
    check_day("REC_20261209_000000_01.wav", "2026-12-09");
    check_day("REC_20240229_000000.wav", "2024-02-29");
    check_day("REC_20260229_000000.wav", "undated");
    check_day("REC_FALLBACK_0001.opus", "undated");
    check_day("REC_20260001_000000.wav", "undated");

    static ogg_opus_t ogg;
    uint8_t packet[OGG_OPUS_PACKET_BYTES] = {0};
    FILE *file = tmpfile();
    assert(file && ogg_opus_open(&ogg, file, 123, 312));
    for (int i = 0; i < 51; ++i) assert(ogg_opus_append(&ogg, packet));
    long recovered_length = ftell(file), truncate_at = -1;
    assert(fputs("OggS\0broken", file) >= 0);
    assert(ogg_opus_recover(file, &truncate_at) == 1 && truncate_at == recovered_length);
    assert(ogg_opus_recover(file, &truncate_at) == 1 && truncate_at == recovered_length);
    assert(fseek(file, recovered_length - 3, SEEK_SET) == 0 && fputc(1, file) == 1);
    assert(ogg_opus_recover(file, &truncate_at) == 0); /* corrupt audio page is not promoted */
    assert(fclose(file) == 0);

    file = tmpfile();
    assert(file && ogg_opus_open(&ogg, file, 456, 312));
    assert(ogg_opus_recover(file, &truncate_at) == 0);
    assert(fseek(file, 0, SEEK_END) == 0 && ogg_opus_append(&ogg, packet));
    assert(ogg_opus_finish(&ogg, 315));
    long size = ftell(file);
    assert(ogg_opus_recover(file, &truncate_at) == 1 && truncate_at == size);
    assert(fclose(file) == 0);
    puts("Opus container recovery and recording date tests passed");
    return 0;
}
