/* SPDX-License-Identifier: MPL-2.0 */
/* USB event thread only. The callbacks normally finish by submitting the
 * next transfer. Their return times are a proxy for submissions, never a
 * measurement of the controller's queue or the USB frame timestamps. */
#ifndef APPLE_TIMING_H
#define APPLE_TIMING_H

enum { AT_RX, AT_TX, AT_POLL, AT_LOG, AT_KINDS, AT_HISTORY = 512 };
typedef struct {
    double end, interval, duration;
    int kind;
} apple_interval;

typedef struct {
    double last[AT_KINDS];
    apple_interval history[AT_HISTORY];
    unsigned next;
} apple_timing;

typedef struct {
    double gap[2], age[2], duration[AT_KINDS];
    unsigned long sample;
    int polling;
} apple_hit;

static void apple_timing_add(apple_timing *t, int kind, double start, double end)
{
    apple_interval *i = &t->history[t->next++ % AT_HISTORY];
    i->kind = kind;
    i->end = end;
    i->interval = t->last[kind] ? end - t->last[kind] : 0;
    i->duration = end - start;
    t->last[kind] = end;
}

/* Include the time waiting for this RX callback. Exclude handling of the
 * hit itself, particularly the existing dropout log write. Times in ms. */
static apple_hit apple_timing_hit(const apple_timing *t, double now, unsigned long sample, int polling)
{
    apple_hit h = {0};
    unsigned j;
    h.sample = sample;
    h.polling = polling;
    for (j = AT_RX; j <= AT_TX; ++j)
        if (t->last[j]) h.gap[j] = (now - t->last[j]) * 1000;
    for (j = 0; j < AT_HISTORY; ++j) {
        const apple_interval *i = &t->history[(t->next - 1 - j) % AT_HISTORY];
        int k = i->kind;
        if (!i->end || now - i->end > 0.100) break;
        if (k <= AT_TX && i->interval * 1000 > h.gap[k]) {
            h.gap[k] = i->interval * 1000;
            h.age[k] = (now - i->end) * 1000;
        }
        if (i->duration * 1000 > h.duration[k]) h.duration[k] = i->duration * 1000;
    }
    return h;
}
#endif
