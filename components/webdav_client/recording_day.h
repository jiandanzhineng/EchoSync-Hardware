#pragma once

#include <stdbool.h>
#include <string.h>

static inline void recording_day(const char *name, char day[static 11])
{
    memcpy(day, "undated", sizeof("undated"));
    if (strncmp(name, "REC_", 4) || strlen(name) < 23 || name[12] != '_') return;
    for (int i = 4; i < 19; ++i) {
        if (i != 12 && (name[i] < '0' || name[i] > '9')) return;
    }
    int y = (name[4]-'0')*1000 + (name[5]-'0')*100 + (name[6]-'0')*10 + name[7]-'0';
    int m = (name[8]-'0')*10 + name[9]-'0';
    int d = (name[10]-'0')*10 + name[11]-'0';
    const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    if (y < 2000 || m < 1 || m > 12 || d < 1 || d > days[m-1] + (m == 2 && leap)) return;
    memcpy(day, name + 4, 4);
    day[4] = day[7] = '-';
    memcpy(day + 5, name + 8, 2);
    memcpy(day + 8, name + 10, 2);
    day[10] = '\0';
}
