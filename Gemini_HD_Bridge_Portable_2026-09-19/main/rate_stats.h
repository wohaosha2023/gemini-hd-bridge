#pragma once

#include <stdint.h>
#include <string.h>

#define RATE_HISTOGRAM_MAX_MS 255U

typedef struct {
    uint64_t reports;
    int64_t first_us;
    int64_t last_us;
    uint32_t min_interval_us;
    uint32_t max_interval_us;
    uint32_t intervals;
    uint32_t histogram[RATE_HISTOGRAM_MAX_MS + 1U];
    uint64_t over_8ms, over_16ms, over_32ms, over_64ms;
    uint64_t over_128ms, over_250ms, over_500ms, over_1000ms;
} rate_stats_t;

static inline void rate_stats_reset(rate_stats_t *stats)
{
    memset(stats, 0, sizeof(*stats));
}

static inline void rate_stats_record(rate_stats_t *stats, int64_t now_us)
{
    stats->reports++;
    if (stats->first_us == 0) stats->first_us = now_us;
    if (stats->last_us != 0) {
        uint32_t interval = (uint32_t)(now_us - stats->last_us);
        if (interval > 8000) ++stats->over_8ms;
        if (interval > 16000) ++stats->over_16ms;
        if (interval > 32000) ++stats->over_32ms;
        if (interval > 64000) ++stats->over_64ms;
        if (interval > 128000) ++stats->over_128ms;
        if (interval > 250000) ++stats->over_250ms;
        if (interval > 500000) ++stats->over_500ms;
        if (interval > 1000000) ++stats->over_1000ms;
        if (stats->intervals == 0 || interval < stats->min_interval_us) {
            stats->min_interval_us = interval;
        }
        if (interval > stats->max_interval_us) stats->max_interval_us = interval;
        uint32_t bin = interval / 1000U;
        if (bin > RATE_HISTOGRAM_MAX_MS) bin = RATE_HISTOGRAM_MAX_MS;
        stats->histogram[bin]++;
        stats->intervals++;
    }
    stats->last_us = now_us;
}

static inline uint32_t rate_stats_percentile_ms(const rate_stats_t *stats,
                                                 uint32_t percentile)
{
    if (stats->intervals == 0) return 0;
    uint32_t target = (stats->intervals * percentile + 99U) / 100U;
    uint32_t cumulative = 0;
    for (uint32_t i = 0; i <= RATE_HISTOGRAM_MAX_MS; ++i) {
        cumulative += stats->histogram[i];
        if (cumulative >= target) return i;
    }
    return RATE_HISTOGRAM_MAX_MS;
}
