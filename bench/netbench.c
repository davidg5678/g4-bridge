/* UDP link benchmark between the modern Mac (host) and the iMac G4 (client).
 *   netbench sink PORT SECONDS          receive paced packets, report rate/loss/jitter
 *   netbench blast HOST PORT MBPS SECS SIZE   send paced packets of SIZE bytes at MBPS
 *   netbench echo PORT SECONDS          reflect packets back to the sender
 *   netbench ping HOST PORT COUNT SIZE  round-trip times via an echo peer
 * Builds for both ppc (big-endian) and arm64; header fields are in network order.
 */
#include "common.h"
#include <unistd.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>

/* Real-time scheduling, as Core Audio uses: guarantees `comp` us of CPU every `period` us.
   Enabled with RT=1 in the environment so the benchmark can compare. */
static void maybe_realtime(void) {
    const char *e = getenv("RT");
    if (!e || *e != '1') return;
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    double us_to_abs = 1000.0 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t pol;
    pol.period = (uint32_t)(1000 * us_to_abs);       /* 1 ms */
    pol.computation = (uint32_t)(200 * us_to_abs);   /* up to 0.2 ms of it */
    pol.constraint = (uint32_t)(1000 * us_to_abs);
    pol.preemptible = 1;
    kern_return_t r = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                                        (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    printf("realtime thread policy: %s\n", r == KERN_SUCCESS ? "on" : "FAILED");
}

#define END_SEQ 0xFFFFFFFFu
typedef struct { uint32_t seq; uint32_t total; } Hdr;

static int udp_socket(int port, int rcvbuf) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) { perror("socket"); exit(1); }
    /* Leopard rejects requests near kern.ipc.maxsockbuf (mbuf overhead counts), and the
       failure is silent if unchecked: step down until one sticks. */
    while (rcvbuf >= 65536 && setsockopt(s, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) != 0)
        rcvbuf -= rcvbuf / 8;
    int sndbuf = 1 << 20; setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    if (port) {
        struct sockaddr_in a; memset(&a, 0, sizeof a);
        a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s, (struct sockaddr *)&a, sizeof a)) { perror("bind"); exit(1); }
    }
    return s;
}

static void set_timeout(int s, double sec) {
    struct timeval tv = { (long)sec, (int)((sec - (long)sec) * 1e6) };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

static struct sockaddr_in addr_of(const char *host, int port) {
    struct sockaddr_in a; memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { fprintf(stderr, "bad address %s\n", host); exit(1); }
    return a;
}

/* System-wide CPU ticks (all processes + kernel), for "how busy was the iMac". */
static void cpu_ticks(uint64_t *busy, uint64_t *total) {
    host_cpu_load_info_data_t li; mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&li, &n);
    *busy = (uint64_t)li.cpu_ticks[CPU_STATE_USER] + li.cpu_ticks[CPU_STATE_SYSTEM] + li.cpu_ticks[CPU_STATE_NICE];
    *total = *busy + li.cpu_ticks[CPU_STATE_IDLE];
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y;
}

/* ---- sink: count packets per test run (a run ends with END_SEQ packets) ---- */
static void do_sink(int port, double secs) {
    int s = udp_socket(port, 4 << 20);
    int got_rcvbuf; socklen_t l = sizeof got_rcvbuf;
    getsockopt(s, SOL_SOCKET, SO_RCVBUF, &got_rcvbuf, &l);
    printf("sink: port %d, SO_RCVBUF %d\n", port, got_rcvbuf); fflush(stdout);
    set_timeout(s, 1.0);
    static uint8_t buf[65536];
    { uint64_t b0, t0, b1, t1; cpu_ticks(&b0, &t0); usleep(1500000); cpu_ticks(&b1, &t1);
      printf("idle baseline: system CPU %.0f%% busy\n", t1 > t0 ? 100.0 * (b1 - b0) / (t1 - t0) : 0); fflush(stdout); }
    double deadline = now_us() + secs * 1e6;
    int run = 0;
    while (now_us() < deadline) {
        uint32_t expected = 0, total = 0, recvd = 0, reordered = 0, maxseq = 0;
        uint64_t bytes = 0;
        double first = 0, last = 0, prev = 0, gap_max = 0;
        double *gaps = malloc(sizeof(double) * 400000); int ngaps = 0;
        uint64_t cb0 = 0, ct0 = 0, cb1 = 0, ct1 = 0;
        for (;;) {
            ssize_t n = recv(s, buf, sizeof buf, 0);
            if (n < 0) { if (now_us() > deadline) break; if (recvd) break; else continue; }
            if (n < (ssize_t)sizeof(Hdr)) continue;
            Hdr h; memcpy(&h, buf, sizeof h);
            uint32_t seq = ntohl(h.seq);
            double t = now_us();
            if (seq == END_SEQ) { total = ntohl(h.total); break; }
            if (!recvd) cpu_ticks(&cb0, &ct0);
            cpu_ticks(&cb1, &ct1);
            if (!recvd) first = t; else { double g = t - prev; if (g > gap_max) gap_max = g; if (ngaps < 400000) gaps[ngaps++] = g; }
            prev = last = t;
            if (seq < expected) reordered++;
            if (seq + 1 > expected) expected = seq + 1;
            if (seq > maxseq) maxseq = seq;
            recvd++; bytes += n;
        }
        if (!recvd) { free(gaps); continue; }
        if (!total) total = maxseq + 1;
        /* drain the remaining END packets */
        set_timeout(s, 0.2); while (recv(s, buf, sizeof buf, 0) > 0) {} set_timeout(s, 1.0);
        double dur = (last - first) / 1e6;
        qsort(gaps, ngaps, sizeof(double), cmp_double);
        double p50 = ngaps ? gaps[ngaps / 2] : 0, p99 = ngaps ? gaps[(int)(ngaps * 0.99)] : 0;
        printf("run %d: %u/%u datagrams of %u B (%.3f%% loss), %u reordered, %.2f MB/s over %.2fs; "
               "system CPU %.0f%% busy; gap p50 %.0f p99 %.0f max %.0f us\n",
               ++run, recvd, total, recvd ? (unsigned)(bytes / recvd) : 0, total ? 100.0 * (total - recvd) / total : 0,
               reordered, dur > 0 ? bytes / dur / 1e6 : 0, dur,
               ct1 > ct0 ? 100.0 * (cb1 - cb0) / (ct1 - ct0) : 0, p50, p99, gap_max);
        fflush(stdout);
        free(gaps);
    }
}

/* ---- blast: paced sender ---- */
static void do_blast(const char *host, int port, double mbps, double secs, int size) {
    int s = udp_socket(0, 0);
    struct sockaddr_in to = addr_of(host, port);
    static uint8_t buf[65536];
    for (int i = 0; i < size; i++) buf[i] = (uint8_t)(i * 31);
    double interval = size * 8.0 / mbps;   /* microseconds per packet */
    uint32_t n = (uint32_t)(secs * 1e6 / interval);
    double t0 = now_us(), next = t0;
    uint32_t sent = 0, eagain = 0;
    for (uint32_t i = 0; i < n; i++) {
        while (now_us() < next) {}
        Hdr h = { htonl(i), htonl(n) }; memcpy(buf, &h, sizeof h);
        while (sendto(s, buf, size, 0, (struct sockaddr *)&to, sizeof to) < 0) {
            if (errno != ENOBUFS && errno != EAGAIN) { perror("sendto"); exit(1); }
            eagain++;
        }
        sent++; next += interval;
    }
    double dur = (now_us() - t0) / 1e6;
    usleep(100000);
    for (int k = 0; k < 5; k++) {
        Hdr h = { htonl(END_SEQ), htonl(n) }; memcpy(buf, &h, sizeof h);
        sendto(s, buf, sizeof h, 0, (struct sockaddr *)&to, sizeof to); usleep(20000);
    }
    printf("blast: %u x %d B at target %.1f Mbit/s -> actual %.1f Mbit/s (%.2f MB/s) over %.2fs%s\n",
           sent, size, mbps, sent * size * 8.0 / dur / 1e6, sent * (double)size / dur / 1e6, dur,
           eagain ? " (send buffer full at times)" : "");
}

/* ---- echo / ping ---- */
static void do_echo(int port, double secs) {
    int s = udp_socket(port, 1 << 20);
    set_timeout(s, 0.5);
    static uint8_t buf[65536];
    double deadline = now_us() + secs * 1e6;
    printf("echo: port %d\n", port); fflush(stdout);
    while (now_us() < deadline) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        ssize_t n = recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n > 0) sendto(s, buf, n, 0, (struct sockaddr *)&from, fl);
    }
}

static void do_ping(const char *host, int port, int count, int size) {
    int s = udp_socket(0, 1 << 20);
    struct sockaddr_in to = addr_of(host, port);
    set_timeout(s, 0.5);
    static uint8_t buf[65536];
    double *rtt = malloc(sizeof(double) * count); int ok = 0, lost = 0;
    for (int i = 0; i < count; i++) {
        Hdr h = { htonl(i), htonl(count) }; memcpy(buf, &h, sizeof h);
        double t0 = now_us();
        sendto(s, buf, size, 0, (struct sockaddr *)&to, sizeof to);
        for (;;) {
            ssize_t n = recv(s, buf, sizeof buf, 0);
            if (n < 0) { lost++; break; }
            Hdr r; memcpy(&r, buf, sizeof r);
            if (ntohl(r.seq) == (uint32_t)i) { rtt[ok++] = now_us() - t0; break; }
        }
        usleep(2000);
    }
    qsort(rtt, ok, sizeof(double), cmp_double);
    if (ok) printf("ping %4d B: %d ok, %d lost; RTT min %.0f  p50 %.0f  p90 %.0f  p99 %.0f  max %.0f us\n",
                   size, ok, lost, rtt[0], rtt[ok / 2], rtt[(int)(ok * 0.9)], rtt[(int)(ok * 0.99)], rtt[ok - 1]);
    else printf("ping %d B: all %d lost\n", size, lost);
}

int main(int argc, char **argv) {
    maybe_realtime();
    if (argc >= 4 && !strcmp(argv[1], "sink"))  { do_sink(atoi(argv[2]), atof(argv[3])); return 0; }
    if (argc >= 7 && !strcmp(argv[1], "blast")) { do_blast(argv[2], atoi(argv[3]), atof(argv[4]), atof(argv[5]), atoi(argv[6])); return 0; }
    if (argc >= 4 && !strcmp(argv[1], "echo"))  { do_echo(atoi(argv[2]), atof(argv[3])); return 0; }
    if (argc >= 6 && !strcmp(argv[1], "ping"))  { do_ping(argv[2], atoi(argv[3]), atoi(argv[4]), atoi(argv[5])); return 0; }
    fprintf(stderr, "usage:\n  netbench sink PORT SECS\n  netbench blast HOST PORT MBPS SECS SIZE\n"
                    "  netbench echo PORT SECS\n  netbench ping HOST PORT COUNT SIZE\n");
    return 1;
}
