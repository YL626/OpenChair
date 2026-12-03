#define _POSIX_C_SOURCE 200809L

/* oc_bq unit and concurrency tests (S10.5 baseline; experiment tooling). */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "oc_bq.h"

static int failures;

#define CHECK(c)                                                                     \
    do {                                                                             \
        if (!(c)) {                                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);             \
            failures++;                                                              \
        }                                                                            \
    } while (0)

static uint64_t mono(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static struct oc_bq_item item(uint32_t seq, uint8_t src)
{
    struct oc_bq_item it = {.instance = 1};
    it.s.seq = seq;
    it.s.source = src;
    return it;
}

static void test_fifo_drop_close(void)
{
    struct oc_bq q;
    CHECK(oc_bq_init(&q, 0) == -EINVAL);
    CHECK(oc_bq_init(&q, OC_BQ_MAX_CAP + 1) == -EINVAL);
    CHECK(oc_bq_init(&q, 3) == 0);
    for (uint32_t k = 0; k < 3; k++)
        CHECK(oc_bq_push(&q, 0, &(struct oc_bq_item){.s.seq = k}) == 0);
    CHECK(oc_bq_push(&q, 0, &(struct oc_bq_item){.s.seq = 3}) == -EAGAIN);   /* full: new one dropped */
    CHECK(oc_bq_push(&q, 1, &(struct oc_bq_item){.s.seq = 100}) == 0);       /* other ring unaffected */
    CHECK(oc_bq_push(&q, 2, &(struct oc_bq_item){0}) == -EINVAL);
    struct oc_bq_stats st;
    CHECK(oc_bq_stats(&q, 0, &st) == 0 && st.pushed == 3 && st.dropped == 1 && st.len == 3 && st.high_water == 3);
    /* round robin between rings, FIFO within a ring */
    struct oc_bq_item out;
    unsigned ring = 9;
    uint32_t got[4];
    unsigned rings[4];
    for (int k = 0; k < 4; k++) {
        CHECK(oc_bq_pop(&q, &out, &ring, mono()) == 1);
        got[k] = out.s.seq;
        rings[k] = ring;
    }
    CHECK(rings[0] == 0 && got[0] == 0 && rings[1] == 1 && got[1] == 100 && got[2] == 1 && got[3] == 2);
    const uint64_t t = mono();
    CHECK(oc_bq_pop(&q, &out, &ring, t + 20000000ull) == 0);                 /* empty: deadline */
    CHECK(mono() - t >= 19000000ull);
    CHECK(oc_bq_push(&q, 0, &(struct oc_bq_item){.s.seq = 7}) == 0);
    oc_bq_close(&q);
    CHECK(oc_bq_push(&q, 0, &(struct oc_bq_item){0}) == -EPIPE);
    CHECK(oc_bq_pop(&q, &out, &ring, mono()) == 1 && out.s.seq == 7);       /* drains after close */
    CHECK(oc_bq_pop(&q, &out, &ring, mono() + 1000000000ull) == -EPIPE);    /* no wait once closed */
    CHECK(oc_bq_stats(&q, 0, &st) == 0 && st.dropped == 1 && st.popped == 4);
    oc_bq_destroy(&q);
}

/* Two producers (one per ring) racing one consumer through a small ring:
 * every item is either delivered in order or counted as dropped. */
enum { N = 200000 };
struct prod {
    struct oc_bq *q;
    unsigned ring;
    uint64_t ok, drop;
};

static void *producer(void *arg)
{
    struct prod *p = arg;
    for (uint32_t k = 0; k < N; k++) {
        struct oc_bq_item it = item(k, (uint8_t)(p->ring + 1));
        const int rc = oc_bq_push(p->q, p->ring, &it);
        if (rc == 0)
            p->ok++;
        else if (rc == -EAGAIN)
            p->drop++;
    }
    return nullptr;
}

static void *closer(void *arg)
{
    struct timespec d = {0, 300000000};
    nanosleep(&d, nullptr);
    oc_bq_close(arg);
    return nullptr;
}

static void test_concurrent_order_and_accounting(void)
{
    struct oc_bq q;
    CHECK(oc_bq_init(&q, 16) == 0);
    struct prod p[2] = {{&q, 0, 0, 0}, {&q, 1, 0, 0}};
    pthread_t th[2];
    for (int i = 0; i < 2; i++)
        CHECK(pthread_create(&th[i], nullptr, producer, &p[i]) == 0);
    int64_t last[2] = {-1, -1};
    uint64_t popped[2] = {0, 0};
    bool order_ok = true, joined = false;
    pthread_t c;
    for (;;) {
        struct oc_bq_item out;
        unsigned ring;
        const int rc = oc_bq_pop(&q, &out, &ring, mono() + 50000000ull);
        if (rc == 1) {
            if ((int64_t)out.s.seq <= last[ring] || out.s.source != ring + 1)
                order_ok = false;
            last[ring] = out.s.seq;
            popped[ring]++;
        } else if (rc == 0 && !joined) {
            for (int i = 0; i < 2; i++)
                CHECK(pthread_join(th[i], nullptr) == 0);
            joined = true;
            CHECK(pthread_create(&c, nullptr, closer, &q) == 0);
        } else if (rc == -EPIPE) {
            break;
        }
    }
    CHECK(order_ok);
    for (int i = 0; i < 2; i++) {
        struct oc_bq_stats st;
        CHECK(oc_bq_stats(&q, (unsigned)i, &st) == 0);
        CHECK(p[i].ok + p[i].drop == N);
        CHECK(st.pushed == p[i].ok && st.dropped == p[i].drop && st.popped == popped[i] && st.len == 0);
        CHECK(popped[i] == p[i].ok);
        printf("ring %d: pushed=%llu dropped=%llu popped=%llu high_water=%u\n", i, (unsigned long long)st.pushed,
               (unsigned long long)st.dropped, (unsigned long long)st.popped, st.high_water);
    }
    if (joined)
        CHECK(pthread_join(c, nullptr) == 0);         /* the closer may still be broadcasting */
    oc_bq_destroy(&q);
}

int main(void)
{
    test_fifo_drop_close();
    test_concurrent_order_and_accounting();
    if (failures) {
        fprintf(stderr, "test_bq: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_bq: OK\n");
    return 0;
}
