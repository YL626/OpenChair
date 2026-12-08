#define _POSIX_C_SOURCE 200809L

#include "oc_bq.h"

#include <errno.h>
#include <string.h>
#include <time.h>

int oc_bq_init(struct oc_bq *q, uint32_t cap)
{
    if (q == nullptr || cap == 0 || cap > OC_BQ_MAX_CAP)
        return -EINVAL;
    memset(q, 0, sizeof *q);
    q->cap = cap;
    int rc = pthread_mutex_init(&q->mu, nullptr);
    if (rc != 0)
        return -rc;
    pthread_condattr_t ca;
    rc = pthread_condattr_init(&ca);
    if (rc == 0) {
        rc = pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
        if (rc == 0)
            rc = pthread_cond_init(&q->cv, &ca);
        (void)pthread_condattr_destroy(&ca);
    }
    if (rc != 0) {
        (void)pthread_mutex_destroy(&q->mu);
        return -rc;
    }
    return 0;
}

void oc_bq_destroy(struct oc_bq *q)
{
    if (q == nullptr)
        return;
    (void)pthread_cond_destroy(&q->cv);
    (void)pthread_mutex_destroy(&q->mu);
}

int oc_bq_push(struct oc_bq *q, unsigned ring, const struct oc_bq_item *it)
{
    if (q == nullptr || it == nullptr || ring >= OC_BQ_RINGS)
        return -EINVAL;
    int rc;
    bool wake = false;
    pthread_mutex_lock(&q->mu);
    struct oc_bq_ring *r = &q->r[ring];
    if (q->closed) {
        rc = -EPIPE;
    } else if (r->len == q->cap) {
        r->dropped++;
        rc = -EAGAIN;
    } else {
        r->item[(r->head + r->len) % q->cap] = *it;
        r->len++;
        r->pushed++;
        if (r->len > r->high_water)
            r->high_water = r->len;
        wake = q->consumer_waiting;
        rc = 0;
    }
    pthread_mutex_unlock(&q->mu);
    if (wake)
        pthread_cond_signal(&q->cv);
    return rc;
}

static bool take(struct oc_bq *q, struct oc_bq_item *out, unsigned *out_ring)
{
    for (unsigned k = 0; k < OC_BQ_RINGS; k++) {
        const unsigned i = (q->next_ring + k) % OC_BQ_RINGS;
        struct oc_bq_ring *r = &q->r[i];
        if (r->len == 0)
            continue;
        *out = r->item[r->head];
        r->head = (r->head + 1) % q->cap;
        r->len--;
        r->popped++;
        *out_ring = i;
        q->next_ring = (i + 1) % OC_BQ_RINGS;
        return true;
    }
    return false;
}

int oc_bq_pop(struct oc_bq *q, struct oc_bq_item *out, unsigned *out_ring, uint64_t deadline_ns)
{
    if (q == nullptr || out == nullptr || out_ring == nullptr)
        return -EINVAL;
    const struct timespec dl = {.tv_sec = (time_t)(deadline_ns / 1000000000ull),
                                .tv_nsec = (long)(deadline_ns % 1000000000ull)};
    int rc;
    pthread_mutex_lock(&q->mu);
    for (;;) {
        if (take(q, out, out_ring)) {
            rc = 1;
            break;
        }
        if (q->closed) {
            rc = -EPIPE;
            break;
        }
        q->consumer_waiting = true;
        const int w = pthread_cond_timedwait(&q->cv, &q->mu, &dl);
        q->consumer_waiting = false;
        if (w == ETIMEDOUT && !take(q, out, out_ring)) {
            rc = q->closed ? -EPIPE : 0;
            break;
        } else if (w == ETIMEDOUT) {
            rc = 1;
            break;
        }
    }
    pthread_mutex_unlock(&q->mu);
    return rc;
}

void oc_bq_close(struct oc_bq *q)
{
    if (q == nullptr)
        return;
    pthread_mutex_lock(&q->mu);
    q->closed = true;
    pthread_mutex_unlock(&q->mu);
    pthread_cond_broadcast(&q->cv);
}

int oc_bq_stats(struct oc_bq *q, unsigned ring, struct oc_bq_stats *out)
{
    if (q == nullptr || out == nullptr || ring >= OC_BQ_RINGS)
        return -EINVAL;
    pthread_mutex_lock(&q->mu);
    const struct oc_bq_ring *r = &q->r[ring];
    *out = (struct oc_bq_stats){.pushed = r->pushed, .dropped = r->dropped, .popped = r->popped,
                                .len = r->len, .high_water = r->high_water};
    pthread_mutex_unlock(&q->mu);
    return 0;
}
