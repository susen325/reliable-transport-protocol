#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <stddef.h>
#include <assert.h>
#include <poll.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <netinet/in.h>

#include "rlib.h"

/*
 * Reliable Transport Protocol Implementation over UDP
 *
 * Architecture & Features:
 *   - Full-duplex sliding-window transport (SWS = RWS = cc->window)
 *   - Cumulative acknowledgements with piggybacking on outbound data
 *   - RFC 1071 Internet Checksum error detection
 *   - Out-of-order packet buffering and in-order sequential delivery
 *   - Retransmission timeout tracking via fine-grained CLOCK_MONOTONIC
 *   - Nagle-style conservation (at most 1 unACKed short packet in flight)
 *   - Flow control with receiver output buffer space management
 *   - Three-way close teardown with 2*MSL / 2*timeout wait state
 */

#define MAX_PAYLOAD     500
#define HDR_SIZE        12      /* Data packet header size (bytes) */
#define ACK_SIZE         8      /* Pure ACK packet size (bytes) */
#define MAX_RETRIES      5      /* Maximum consecutive timeouts before giving up */

/* Debug logging: active only when executed with -d */
#define DBG(...) do { if (opt_debug) fprintf (stderr, __VA_ARGS__); } while (0)

/* Circular buffer slot for sliding window */
typedef struct {
    packet_t        pkt;            /* Stored packet payload copy */
    int             pkt_len;        /* Wire length of packet */
    int             in_use;         /* Occupied flag (1 = occupied, 0 = empty) */
    int             retries;        /* Retransmission attempt count */
    struct timespec sent_at;        /* Timestamp of last transmission */
    int             bytes_flushed;  /* Bytes transferred to conn_output */
} slot_t;

/* Per-connection state machine */
struct reliable_state {
    rel_t  *next;
    rel_t **prev;
    conn_t *c;

    /* Configuration */
    int     window;                 /* Sliding window capacity */
    int     timeout_ms;             /* Retransmission timeout in milliseconds */

    /* Sender state */
    slot_t  *sbuf;                  /* Sender sliding window buffer */
    uint32_t send_base;             /* Sequence number of oldest unacknowledged packet */
    uint32_t send_next;             /* Sequence number for next outgoing packet */
    int      eof_sent;              /* EOF packet transmission flag */
    int      input_eof;             /* Local standard input EOF flag */

    /* Nagle staging buffer */
    char    pending[MAX_PAYLOAD];
    int     pending_len;

    /* Receiver state */
    slot_t  *rbuf;                  /* Receiver sliding window buffer */
    uint32_t recv_next;             /* Next expected in-order sequence number */
    int      eof_recvd;             /* Remote EOF packet received flag */
    uint32_t eof_seqno;             /* Sequence number of received EOF packet */

    /* Teardown state */
    int             teardown_waiting;  /* 2*MSL wait state active flag */
    struct timespec teardown_time;     /* Timestamp when teardown wait initiated */
    int             destroyed;         /* Destruction guard flag */
};

rel_t *rel_list;

/* Calculate elapsed time in milliseconds between two monotonic timestamps */
static long
ms_elapsed (const struct timespec *from, const struct timespec *to)
{
    return (to->tv_sec - from->tv_sec) * 1000L
         + (to->tv_nsec - from->tv_nsec) / 1000000L;
}

/* Map sequence number to circular buffer slot index */
static inline int
SIDX (uint32_t seqno, int window)
{
    return (int)((seqno - 1) % (uint32_t)window);
}

/*
 * Validate arriving packet integrity and structure.
 * Handles network zero-padding by checking length against plen.
 * Returns 1 if valid, 0 if corrupt or malformed.
 */
static int
pkt_ok (packet_t *pkt, size_t n)
{
    if (n < ACK_SIZE)
        return 0;

    uint16_t plen = ntohs (pkt->len);
    if (plen < ACK_SIZE || (size_t)plen > n || (size_t)plen > sizeof (packet_t))
        return 0;
    if (plen > ACK_SIZE && plen < HDR_SIZE)
        return 0;

    uint16_t saved = pkt->cksum;
    pkt->cksum = 0;
    uint16_t got = cksum (pkt, (int)plen);
    pkt->cksum = saved;

    return (got == saved);
}

/* Transmit a standalone cumulative acknowledgement packet */
static void
send_ack (rel_t *r, uint32_t ackno)
{
    packet_t a;
    memset (&a, 0, sizeof a);
    a.len   = htons (ACK_SIZE);
    a.ackno = htonl (ackno);
    a.cksum = 0;
    a.cksum = cksum (&a, ACK_SIZE);
    conn_sendpkt (r->c, &a, ACK_SIZE);
    DBG ("[ACK-SEND] ackno=%u\n", ackno);
}

/*
 * Process cumulative acknowledgement received from peer.
 * Discards out-of-range acknowledgements, resets retransmit counters
 * on active packets, and frees acknowledged sender slots.
 */
static void
process_ack (rel_t *r, uint32_t ackno)
{
    if (ackno < r->send_base || ackno > r->send_next) {
        DBG ("[ACK] ackno=%u outside [%u,%u], ignored\n",
             ackno, r->send_base, r->send_next);
        return;
    }

    /* Reset retry counts of outstanding slots upon hearing from peer */
    for (uint32_t s = ackno; s < r->send_next; s++)
        r->sbuf[SIDX (s, r->window)].retries = 0;

    if (ackno > r->send_base) {
        for (uint32_t s = r->send_base; s < ackno; s++) {
            slot_t *sl = &r->sbuf[SIDX (s, r->window)];
            sl->in_use  = 0;
            sl->retries = 0;
        }
        r->send_base = ackno;
        rel_read (r);
    }
}

/*
 * Initiate 2*MSL teardown wait if all termination criteria are satisfied:
 * remote EOF received & flushed, local stdin at EOF, and all sent data ACKed.
 */
static void
try_teardown (rel_t *r)
{
    if (r->destroyed || r->teardown_waiting)
        return;

    int send_done = r->eof_sent  && (r->send_base >= r->send_next);
    int recv_done = r->eof_recvd && (r->recv_next  > r->eof_seqno);

    if (send_done && recv_done && r->input_eof) {
        r->teardown_waiting = 1;
        clock_gettime (CLOCK_MONOTONIC, &r->teardown_time);
        DBG ("[TEARDOWN] entering wait state (%ld ms)\n", 2L * (long)r->timeout_ms);
    }
}

/*
 * Flush contiguous in-order received packets to application output.
 * Enforces receiver flow control when output buffer is full, and
 * transmits a single cumulative ACK if sequence number advanced.
 */
static void
flush_recv (rel_t *r)
{
    int advanced = 0;

    while (!r->eof_recvd) {
        int     idx  = SIDX (r->recv_next, r->window);
        slot_t *slot = &r->rbuf[idx];

        if (!slot->in_use)
            break;

        uint32_t seqno = ntohl (slot->pkt.seqno);
        if (seqno != r->recv_next)
            break;

        int payload = slot->pkt_len - HDR_SIZE;

        /* EOF packet */
        if (payload == 0) {
            DBG ("[FLUSH] EOF pkt seqno=%u\n", seqno);
            r->eof_recvd = 1;
            r->eof_seqno = seqno;
            slot->in_use = 0;
            r->recv_next++;
            advanced = 1;
            conn_output (r->c, NULL, 0);
            break;
        }

        /* Data packet */
        int remaining = payload - slot->bytes_flushed;
        size_t space  = conn_bufspace (r->c);
        if (space == 0)
            break;

        int to_write = (int)space < remaining ? (int)space : remaining;
        int written  = conn_output (r->c,
                                    slot->pkt.data + slot->bytes_flushed,
                                    (size_t)to_write);
        if (written < 0)
            written = remaining;

        slot->bytes_flushed += written;
        if (slot->bytes_flushed < payload)
            break;

        DBG ("[FLUSH] seqno=%u fully written (%d bytes)\n", seqno, payload);
        slot->in_use        = 0;
        slot->bytes_flushed = 0;
        r->recv_next++;
        advanced = 1;
    }

    if (advanced)
        send_ack (r, r->recv_next);

    try_teardown (r);
}

/* Allocate and initialize connection state */
rel_t *
rel_create (conn_t *c, const struct sockaddr_storage *ss,
            const struct config_common *cc)
{
    rel_t *r = xmalloc (sizeof *r);
    memset (r, 0, sizeof *r);

    if (!c) {
        c = conn_create (r, ss);
        if (!c) { free (r); return NULL; }
    }

    r->c    = c;
    r->next = rel_list;
    r->prev = &rel_list;
    if (rel_list)
        rel_list->prev = &r->next;
    rel_list = r;

    r->window     = cc->window;
    r->timeout_ms = cc->timeout;

    r->sbuf      = xmalloc ((size_t)r->window * sizeof (slot_t));
    memset (r->sbuf, 0, (size_t)r->window * sizeof (slot_t));
    r->send_base = 1;
    r->send_next = 1;

    r->rbuf      = xmalloc ((size_t)r->window * sizeof (slot_t));
    memset (r->rbuf, 0, (size_t)r->window * sizeof (slot_t));
    r->recv_next = 1;

    DBG ("[CREATE] window=%d timeout=%d ms\n", r->window, r->timeout_ms);
    return r;
}

/* Clean up connection and release allocated buffers */
void
rel_destroy (rel_t *r)
{
    if (r->destroyed)
        return;
    r->destroyed = 1;

    DBG ("[DESTROY] connection destroyed\n");

    if (r->next)
        r->next->prev = r->prev;
    *r->prev = r->next;

    conn_destroy (r->c);
    free (r->sbuf);
    free (r->rbuf);
    free (r);
}

/* Multi-connection demultiplexer stub (unused in single-connection mode) */
void
rel_demux (const struct config_common *cc,
           const struct sockaddr_storage *ss,
           packet_t *pkt, size_t len)
{
    (void)cc; (void)ss; (void)pkt; (void)len;
}

/* Process an incoming datagram from peer */
void
rel_recvpkt (rel_t *r, packet_t *pkt, size_t n)
{
    if (!pkt_ok (pkt, n)) {
        DBG ("[RECV] corrupt/invalid packet dropped (n=%zu)\n", n);
        return;
    }

    uint16_t plen = ntohs (pkt->len);

    /* Pure ACK packet */
    if (plen == ACK_SIZE) {
        uint32_t new_ack = ntohl (pkt->ackno);
        DBG ("[RECV-ACK] ackno=%u send_base=%u\n", new_ack, r->send_base);
        process_ack (r, new_ack);
        try_teardown (r);
        return;
    }

    /* Data packet */
    uint32_t seqno   = ntohl (pkt->seqno);
    int      payload = (int)plen - HDR_SIZE;

    DBG ("[RECV-DATA] seqno=%u payload=%d recv_next=%u\n",
         seqno, payload, r->recv_next);

    /* Process piggybacked ACK */
    process_ack (r, ntohl (pkt->ackno));

    /* Duplicate packet */
    if (seqno < r->recv_next) {
        send_ack (r, r->recv_next);
        if (r->teardown_waiting)
            clock_gettime (CLOCK_MONOTONIC, &r->teardown_time);
        return;
    }

    /* Out-of-window packet */
    if (seqno >= r->recv_next + (uint32_t)r->window) {
        DBG ("[RECV-DATA] seqno=%u outside window, dropped\n", seqno);
        return;
    }

    /* Buffer packet in receive window */
    int     idx  = SIDX (seqno, r->window);
    slot_t *slot = &r->rbuf[idx];

    if (!slot->in_use) {
        memcpy (&slot->pkt, pkt, (size_t)plen);
        slot->pkt_len       = (int)plen;
        slot->in_use        = 1;
        slot->bytes_flushed = 0;
    }
    else {
        /* Already buffered; repeat ACK to keep stalled sender alive */
        send_ack (r, r->recv_next);
    }

    flush_recv (r);
}

/* Read available data from application input and transmit packets */
void
rel_read (rel_t *s)
{
    if (s->eof_sent)
        return;

    /* Read input into pending staging buffer */
    while (s->pending_len < MAX_PAYLOAD && !s->input_eof) {
        int n = conn_input (s->c, s->pending + s->pending_len,
                            (size_t)(MAX_PAYLOAD - s->pending_len));
        if (n < 0) {
            s->input_eof = 1;
            break;
        }
        if (n == 0)
            break;
        s->pending_len += n;
    }

    /* Transmit while window capacity allows */
    while ((int)(s->send_next - s->send_base) < s->window) {
        /* Nagle rule: at most one unacknowledged short packet in flight */
        int unacked_short = 0;
        for (uint32_t seq = s->send_base; seq < s->send_next; seq++) {
            slot_t *sl = &s->sbuf[SIDX (seq, s->window)];
            if (sl->in_use && (sl->pkt_len - HDR_SIZE < MAX_PAYLOAD)) {
                unacked_short = 1;
                break;
            }
        }

        int payload_len = 0;
        if (s->pending_len == MAX_PAYLOAD) {
            payload_len = MAX_PAYLOAD;
        }
        else if (s->pending_len > 0) {
            if (unacked_short)
                break;
            payload_len = s->pending_len;
        }
        else if (s->input_eof && !s->eof_sent) {
            if (unacked_short)
                break;
            payload_len = 0;
        }
        else {
            break;
        }

        int     plen = HDR_SIZE + payload_len;
        int     idx  = SIDX (s->send_next, s->window);
        slot_t *slot = &s->sbuf[idx];

        memset (&slot->pkt, 0, sizeof slot->pkt);
        slot->pkt.len   = htons ((uint16_t)plen);
        slot->pkt.seqno = htonl (s->send_next);
        slot->pkt.ackno = htonl (s->recv_next);
        if (payload_len > 0) {
            memcpy (slot->pkt.data, s->pending, (size_t)payload_len);
            s->pending_len = 0;
        }
        slot->pkt.cksum = 0;
        slot->pkt.cksum = cksum (&slot->pkt, plen);

        slot->pkt_len = plen;
        slot->in_use  = 1;
        slot->retries = 0;
        clock_gettime (CLOCK_MONOTONIC, &slot->sent_at);

        DBG ("[SEND] seqno=%u payload=%d\n", s->send_next, payload_len);
        conn_sendpkt (s->c, &slot->pkt, (size_t)plen);

        s->send_next++;

        if (payload_len == 0 && s->input_eof) {
            s->eof_sent = 1;
            break;
        }

        while (s->pending_len < MAX_PAYLOAD && !s->input_eof) {
            int n = conn_input (s->c, s->pending + s->pending_len,
                                (size_t)(MAX_PAYLOAD - s->pending_len));
            if (n < 0) {
                s->input_eof = 1;
                break;
            }
            if (n == 0)
                break;
            s->pending_len += n;
        }
    }
}

/* Handle application output buffer drain */
void
rel_output (rel_t *r)
{
    flush_recv (r);
}

/* Periodic timer callback: handles packet retransmissions and teardown expiry */
void
rel_timer (void)
{
    struct timespec now;
    clock_gettime (CLOCK_MONOTONIC, &now);

    rel_t *r = rel_list;
    while (r) {
        rel_t *next_r = r->next;

        /* Teardown 2*MSL expiry check */
        if (r->teardown_waiting) {
            long wait_ms = ms_elapsed (&r->teardown_time, &now);
            if (wait_ms >= 2L * (long)r->timeout_ms) {
                DBG ("[TEARDOWN] expired (%ld ms) — destroying\n", wait_ms);
                rel_destroy (r);
            }
            r = next_r;
            continue;
        }

        /* Check outstanding packets for retransmission */
        for (uint32_t seq = r->send_base; seq < r->send_next; seq++) {
            slot_t *sl = &r->sbuf[SIDX (seq, r->window)];
            if (!sl->in_use)
                continue;

            long age = ms_elapsed (&sl->sent_at, &now);
            if (age >= (long)r->timeout_ms) {
                sl->retries++;
                DBG ("[TIMER] retransmit seqno=%u retry=%d age=%ldms\n",
                     seq, sl->retries, age);

                if (sl->retries > MAX_RETRIES) {
                    fprintf (stderr,
                             "%s: no response from peer after %d retries "
                             "(seqno=%u) — giving up\n",
                             progname, MAX_RETRIES, seq);
                    rel_destroy (r);
                    goto next_conn;
                }

                sl->pkt.ackno = htonl (r->recv_next);
                sl->pkt.cksum = 0;
                sl->pkt.cksum = cksum (&sl->pkt, sl->pkt_len);

                clock_gettime (CLOCK_MONOTONIC, &sl->sent_at);
                conn_sendpkt (r->c, &sl->pkt, (size_t)sl->pkt_len);
            }
        }

        try_teardown (r);

        next_conn:
        r = next_r;
    }
}
