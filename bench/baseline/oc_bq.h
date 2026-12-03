#ifndef OC_BQ_H
#define OC_BQ_H

/* oc_bq: bounded thread-to-hub sample queue of the S10.5 single-process
 * baseline (#39). EXPERIMENT ONLY: not part of the openchair executable.
 *
 * ---- What it models ----
 * In the multiprocess design each reader has its own AF_UNIX SOCK_SEQPACKET
 * connection to the hub; the reader sends without blocking and drops (and
 * counts) a sample when the socket buffer is full. Here each source has its
 * own fixed ring of `cap` entries inside one mutex/condvar pair: a producer
 * never blocks (a full ring drops the NEW sample and counts it, like a full
 * socket buffer), and the consumer (hub thread) waits with a deadline. One
 * ring per source keeps one flooding producer from taking the other's space,
 * as separate sockets do.
 *
 * ---- Ordering ----
 * FIFO within a ring. Between rings the consumer alternates (round robin
 * starting after the ring it served last), so neither source starves.
 *
 * ---- Concurrency ----
 * Any number of producers per ring is safe (the mutex serializes them), but
 * the baseline uses one live producer per ring. One consumer. All fields
 * are protected by `mu`; the stats functions take it too.
 *
 * ---- Lifetime ----
 * oc_bq_init / oc_bq_destroy bracket all use; destroy only after every
 * thread using the queue has been joined. oc_bq_close wakes the consumer;
 * after it pushes fail with -EPIPE and pop returns what is left, then -EPIPE.
 * No allocation (fixed arrays). */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "oc_sample.h"

#define OC_BQ_RINGS 2u              /* ring 0 = light, ring 1 = distance */
#define OC_BQ_MAX_CAP 1024u

struct oc_bq_item {
    struct oc_sample s;
    uint32_t instance;              /* the producing worker's instance */
};

struct oc_bq_ring {
    struct oc_bq_item item[OC_BQ_MAX_CAP];
    uint32_t head, len;
    uint64_t pushed, dropped, popped;
    uint32_t high_water;
};

struct oc_bq {
    pthread_mutex_t mu;
    pthread_cond_t cv;              /* CLOCK_MONOTONIC */
    struct oc_bq_ring r[OC_BQ_RINGS];
    uint32_t cap;
    unsigned next_ring;             /* round-robin start for the next pop */
    bool closed;
    bool consumer_waiting;
};

struct oc_bq_stats {
    uint64_t pushed, dropped, popped;
    uint32_t len, high_water;
};

/* cap in 1..OC_BQ_MAX_CAP. Returns 0 or -EINVAL / -errno (pthread init). */
int oc_bq_init(struct oc_bq *q, uint32_t cap);
void oc_bq_destroy(struct oc_bq *q);

/* Never blocks on space. 0 = queued; -EAGAIN = ring full, the item was dropped
 * and counted; -EPIPE = closed (not counted as a drop); -EINVAL = bad ring. */
int oc_bq_push(struct oc_bq *q, unsigned ring, const struct oc_bq_item *it);

/* Waits until an item is available, the queue is closed, or CLOCK_MONOTONIC
 * reaches deadline_ns. 1 = *out and *out_ring filled; 0 = deadline reached;
 * -EPIPE = closed and empty; -EINVAL = bad arguments. */
int oc_bq_pop(struct oc_bq *q, struct oc_bq_item *out, unsigned *out_ring, uint64_t deadline_ns);

void oc_bq_close(struct oc_bq *q);
int oc_bq_stats(struct oc_bq *q, unsigned ring, struct oc_bq_stats *out);

#endif
