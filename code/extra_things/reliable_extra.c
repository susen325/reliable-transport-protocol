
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
 * Extended Reliable Transport Protocol Implementation (reliable_extra.c)
 * Features beyond basic sliding window:
 *   1. Adaptive retransmission timeout (Jacobson/Karels RTT estimation, Karn's rule)
 *   2. Exponential timer back-off (up to 8x base timeout)
 *   3. Fast retransmit triggered on 3 duplicate ACKs
 *   4. Server mode demultiplexing (rel_demux) for multi-peer connections
 *
 * Debug output active only when run with -d.
 */

#define MAX_PAYLOAD     500
#define HDR_SIZE        12      /* data packet header */
#define ACK_SIZE         8      /* ACK-only packet    */
#define MAX_RETRIES      5      /* consecutive timeouts with no word from peer */
#define DUPACK_THRESH    3      /* duplicate ACKs that trigger fast retransmit */
#define BACKOFF_CAP      8      /* max back-off = BACKOFF_CAP * timeout        */

/* Debug print: only when the program is started with -d (opt_debug in rlib) */
#define DBG(...) do { if (opt_debug) fprintf (stderr, __VA_ARGS__); } while (0)

/* One slot in a circular send/receive window buffer */
typedef struct {
    packet_t        pkt;            /* stored packet (full copy)            */
    int             pkt_len;        /* wire length of pkt                   */
    int             in_use;         /* 1 if slot is occupied                */
    int             retries;        /* consecutive timeouts                 */
    struct timespec sent_at;        /* when last sent (CLOCK_MONOTONIC)     */
    struct timespec first_sent;     /* when first sent (for RTT sampling)   */
    int             retransmitted;  /* 1 once resent: no RTT sample (Karn)  */
    long            rto_cur;        /* this packet's timeout, with back-off */
    int             bytes_flushed;  /* bytes already written (recv side)    */
} slot_t;

struct reliable_state {
    rel_t  *next;
    rel_t **prev;
    conn_t *c;

    /* ---- Peer address (server mode demultiplexing) ---- */
    struct sockaddr_storage peer;
    int                     has_peer;

    /* ---- Config ---- */
    int     window;       /* window size                          */
    int     timeout_ms;   /* -t value (initial and maximum RTO)   */

    /* ---- Adaptive RTO (milliseconds) ---- */
    int     have_rtt;     /* 1 after the first RTT sample         */
    long    srtt;         /* smoothed RTT                         */
    long    rttvar;       /* RTT variation                        */
    long    rto;          /* current retransmission timeout       */
    long    min_rto;      /* floor: the rel_timer tick interval   */

    /* ---- Sender ---- */
    slot_t  *sbuf;        /* send window buffer [window] slots    */
    uint32_t send_base;   /* oldest un-ACKed seqno                */
    uint32_t send_next;   /* next seqno to use                    */
    int      eof_sent;    /* 1 after we sent our EOF (0-byte) pkt */
    int      input_eof;   /* 1 after conn_input returned -1       */
    int      dupacks;     /* duplicate ACKs seen for send_base    */

    /* Nagle pending input buffer */
    char    pending[MAX_PAYLOAD];
    int     pending_len;

    /* ---- Receiver ---- */
    slot_t  *rbuf;        /* recv window buffer [window] slots    */
    uint32_t recv_next;   /* next expected in-order seqno (NFE)   */
    int      eof_recvd;   /* 1 after we got the other side's EOF  */
    uint32_t eof_seqno;   /* seqno of the received EOF pkt        */

    /* ---- Teardown (2*MSL Wait) ---- */
    int             teardown_waiting;
    struct timespec teardown_time;
    int             destroyed;
};

rel_t *rel_list;

/* ------------------------------------------------------------------ */
/* Utilities                                                            */
/* ------------------------------------------------------------------ */

static long
ms_elapsed (const struct timespec *from, const struct timespec *to)
{
    return (to->tv_sec - from->tv_sec) * 1000L
         + (to->tv_nsec - from->tv_nsec) / 1000000L;
}

static inline int
SIDX (uint32_t seqno, int window)
{
    return (int)((seqno - 1) % (uint32_t)window);
}

static long
clampl (long v, long lo, long hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* ------------------------------------------------------------------ */
/* Validate incoming packet (accepts padding, rejects truncation).     */
/* ------------------------------------------------------------------ */
static int
pkt_ok (packet_t *pkt, size_t n)
{
    if (n < ACK_SIZE)
        return 0;

    uint16_t plen = ntohs (pkt->len);
    if (plen < ACK_SIZE)
        return 0;
    if ((size_t)plen > n)
        return 0;
    if ((size_t)plen > sizeof (packet_t))
        return 0;
    if (plen > ACK_SIZE && plen < HDR_SIZE)
        return 0;

    uint16_t saved = pkt->cksum;
    pkt->cksum = 0;
    uint16_t got   = cksum (pkt, (int)plen);
    pkt->cksum = saved;
    return got == saved;
}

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

/* Resend one stored packet with a fresh piggybacked ackno */
static void
resend_slot (rel_t *r, slot_t *sl)
{
    sl->pkt.ackno = htonl (r->recv_next);
    sl->pkt.cksum = 0;
    sl->pkt.cksum = cksum (&sl->pkt, sl->pkt_len);
    sl->retransmitted = 1;
    clock_gettime (CLOCK_MONOTONIC, &sl->sent_at);
    conn_sendpkt (r->c, &sl->pkt, (size_t)sl->pkt_len);
}

/* ------------------------------------------------------------------ */
/* Adaptive RTO: Jacobson/Karels estimator (RFC 6298, in ms).          */
/*   first sample:  SRTT = R,  RTTVAR = R/2                             */
/*   afterwards:    RTTVAR = 3/4 RTTVAR + 1/4 |SRTT - R|                */
/*                  SRTT   = 7/8 SRTT   + 1/8 R                         */
/*   RTO = SRTT + 4 RTTVAR, clamped to [timer tick, -t value]           */
/* ------------------------------------------------------------------ */
static void
rtt_sample (rel_t *r, long sample)
{
    if (sample < 0)
        sample = 0;
    if (!r->have_rtt) {
        r->srtt     = sample;
        r->rttvar   = sample / 2;
        r->have_rtt = 1;
    } else {
        long err  = r->srtt > sample ? r->srtt - sample : sample - r->srtt;
        r->rttvar = (3 * r->rttvar + err) / 4;
        r->srtt   = (7 * r->srtt + sample) / 8;
    }
    r->rto = clampl (r->srtt + 4 * r->rttvar, r->min_rto, (long)r->timeout_ms);
    DBG ("[RTT] sample=%ldms srtt=%ld rttvar=%ld rto=%ld\n",
         sample, r->srtt, r->rttvar, r->rto);
}

/* ------------------------------------------------------------------ */
/* Process a cumulative ackno (pure ACK or piggybacked).               */
/* ------------------------------------------------------------------ */
static void
process_ack (rel_t *r, uint32_t ackno)
{
    if (ackno < r->send_base || ackno > r->send_next) {
        DBG ("[ACK] ackno=%u outside [%u,%u], ignored\n",
             ackno, r->send_base, r->send_next);
        return;
    }

    /* Peer is alive: reset retry counters of outstanding packets */
    for (uint32_t s = ackno; s < r->send_next; s++)
        r->sbuf[SIDX (s, r->window)].retries = 0;

    if (ackno > r->send_base) {
        /* RTT sample from the newest packet this ACK covers, only if it
         * was never retransmitted (Karn's rule: ambiguous otherwise). */
        slot_t *newest = &r->sbuf[SIDX (ackno - 1, r->window)];
        if (newest->in_use && !newest->retransmitted) {
            struct timespec now;
            clock_gettime (CLOCK_MONOTONIC, &now);
            rtt_sample (r, ms_elapsed (&newest->first_sent, &now));
        }

        for (uint32_t s = r->send_base; s < ackno; s++) {
            slot_t *sl = &r->sbuf[SIDX (s, r->window)];
            sl->in_use  = 0;
            sl->retries = 0;
        }
        r->send_base = ackno;
        r->dupacks   = 0;

        rel_read (r);
    }
}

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
        DBG ("[TEARDOWN] entering 2*timeout wait (%ld ms)\n",
             2L * (long)r->timeout_ms);
    }
}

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

/* ================================================================== */
/* rel_create                                                           */
/* ================================================================== */
rel_t *
rel_create (conn_t *c, const struct sockaddr_storage *ss,
            const struct config_common *cc)
{
    rel_t *r = xmalloc (sizeof *r);
    memset (r, 0, sizeof *r);

    if (!c) {
        /* Server mode: rlib gives no conn_t; create one for this peer */
        c = conn_create (r, ss);
        if (!c) { free (r); return NULL; }
    }
    if (ss) {
        r->peer     = *ss;
        r->has_peer = 1;
    }

    r->c    = c;
    r->next = rel_list;
    r->prev = &rel_list;
    if (rel_list)
        rel_list->prev = &r->next;
    rel_list = r;

    r->window     = cc->window;
    r->timeout_ms = cc->timeout;

    /* RTO starts at the configured timeout; the floor is the timer tick,
     * since rel_timer cannot notice an expiry sooner than that anyway. */
    r->rto     = cc->timeout;
    r->min_rto = cc->timer > 0 ? cc->timer : cc->timeout / 5;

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

/* ================================================================== */
/* rel_destroy                                                          */
/* ================================================================== */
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

/* ================================================================== */
/* rel_demux — server mode: one UDP socket, many peers.                */
/* Find the connection for this peer address; a valid data packet with */
/* seqno 1 from an unknown address starts a new connection.            */
/* ================================================================== */
void
rel_demux (const struct config_common *cc,
           const struct sockaddr_storage *ss,
           packet_t *pkt, size_t len)
{
    rel_t *r;

    for (r = rel_list; r; r = r->next)
        if (r->has_peer && addreq (&r->peer, ss))
            break;

    if (!r) {
        if (!pkt_ok (pkt, len))
            return;
        if (ntohs (pkt->len) < HDR_SIZE || ntohl (pkt->seqno) != 1)
            return;                     /* not the start of a connection */
        r = rel_create (NULL, ss, cc);
        if (!r)
            return;
        DBG ("[DEMUX] new connection\n");
    }

    rel_recvpkt (r, pkt, len);
}

/* ================================================================== */
/* rel_recvpkt                                                          */
/* ================================================================== */
void
rel_recvpkt (rel_t *r, packet_t *pkt, size_t n)
{
    if (!pkt_ok (pkt, n)) {
        DBG ("[RECV] corrupt/invalid packet dropped (n=%zu)\n", n);
        return;
    }

    uint16_t plen = ntohs (pkt->len);

    /* ---- ACK-only packet ---- */
    if (plen == ACK_SIZE) {
        uint32_t new_ack = ntohl (pkt->ackno);
        DBG ("[RECV-ACK] ackno=%u send_base=%u\n", new_ack, r->send_base);

        /* Fast retransmit: repeated ACKs for send_base mean a later packet
         * arrived but send_base did not.  Resend it after DUPACK_THRESH
         * duplicates instead of waiting for the timer (once per window). */
        if (new_ack == r->send_base && r->send_base < r->send_next) {
            if (++r->dupacks == DUPACK_THRESH) {
                slot_t *sl = &r->sbuf[SIDX (r->send_base, r->window)];
                if (sl->in_use) {
                    DBG ("[FAST-RETX] seqno=%u\n", r->send_base);
                    resend_slot (r, sl);
                }
            }
        }

        process_ack (r, new_ack);
        try_teardown (r);
        return;
    }

    /* ---- Data packet ---- */
    uint32_t seqno   = ntohl (pkt->seqno);
    int      payload = (int)plen - HDR_SIZE;

    DBG ("[RECV-DATA] seqno=%u payload=%d recv_next=%u\n",
         seqno, payload, r->recv_next);

    process_ack (r, ntohl (pkt->ackno));

    if (seqno < r->recv_next) {
        send_ack (r, r->recv_next);
        if (r->teardown_waiting)
            clock_gettime (CLOCK_MONOTONIC, &r->teardown_time);
        return;
    }

    if (seqno >= r->recv_next + (uint32_t)r->window) {
        DBG ("[RECV-DATA] seqno=%u outside window, dropped\n", seqno);
        return;
    }

    int     idx  = SIDX (seqno, r->window);
    slot_t *slot = &r->rbuf[idx];

    if (!slot->in_use) {
        memcpy (&slot->pkt, pkt, (size_t)plen);
        slot->pkt_len       = (int)plen;
        slot->in_use        = 1;
        slot->bytes_flushed = 0;

        /* Out of order: a gap before this packet.  ACK at once (a
         * duplicate of recv_next) so the sender can fast-retransmit. */
        if (seqno > r->recv_next)
            send_ack (r, r->recv_next);
    }
    else {
        /* Already buffered: repeat our ACK so a flow-controlled sender
         * knows we are alive (window stays closed). */
        send_ack (r, r->recv_next);
    }

    flush_recv (r);
}

/* ================================================================== */
/* rel_read — Nagle rule as in reliable.c                               */
/* ================================================================== */
void
rel_read (rel_t *s)
{
    if (s->eof_sent)
        return;

    while (s->pending_len < MAX_PAYLOAD && !s->input_eof) {
        int n = conn_input (s->c, s->pending + s->pending_len,
                            (size_t)(MAX_PAYLOAD - s->pending_len));
        if (n < 0) { s->input_eof = 1; break; }
        if (n == 0) break;
        s->pending_len += n;
    }

    while ((int)(s->send_next - s->send_base) < s->window) {
        int unacked_short = 0;
        for (uint32_t seq = s->send_base; seq < s->send_next; seq++) {
            slot_t *sl = &s->sbuf[SIDX (seq, s->window)];
            if (sl->in_use && (sl->pkt_len - HDR_SIZE < MAX_PAYLOAD)) {
                unacked_short = 1;
                break;
            }
        }

        int payload_len = 0;
        if (s->pending_len == MAX_PAYLOAD)
            payload_len = MAX_PAYLOAD;
        else if (s->pending_len > 0) {
            if (unacked_short) break;
            payload_len = s->pending_len;
        }
        else if (s->input_eof && !s->eof_sent) {
            if (unacked_short) break;
            payload_len = 0;
        }
        else
            break;

        int     plen = HDR_SIZE + payload_len;
        slot_t *slot = &s->sbuf[SIDX (s->send_next, s->window)];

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

        slot->pkt_len       = plen;
        slot->in_use        = 1;
        slot->retries       = 0;
        slot->retransmitted = 0;
        slot->rto_cur       = s->rto;           /* current adaptive RTO */
        clock_gettime (CLOCK_MONOTONIC, &slot->sent_at);
        slot->first_sent    = slot->sent_at;

        DBG ("[SEND] seqno=%u payload=%d rto=%ld\n",
             s->send_next, payload_len, slot->rto_cur);
        conn_sendpkt (s->c, &slot->pkt, (size_t)plen);

        s->send_next++;

        if (payload_len == 0 && s->input_eof) {
            s->eof_sent = 1;
            break;
        }

        while (s->pending_len < MAX_PAYLOAD && !s->input_eof) {
            int n = conn_input (s->c, s->pending + s->pending_len,
                                (size_t)(MAX_PAYLOAD - s->pending_len));
            if (n < 0) { s->input_eof = 1; break; }
            if (n == 0) break;
            s->pending_len += n;
        }
    }
}

void
rel_output (rel_t *r)
{
    flush_recv (r);
}

/* ================================================================== */
/* rel_timer — per-packet adaptive timeout with exponential back-off    */
/* ================================================================== */
void
rel_timer (void)
{
    struct timespec now;
    clock_gettime (CLOCK_MONOTONIC, &now);

    rel_t *r = rel_list;
    while (r) {
        rel_t *next_r = r->next;

        if (r->teardown_waiting) {
            if (ms_elapsed (&r->teardown_time, &now) >= 2L * (long)r->timeout_ms) {
                DBG ("[TEARDOWN] wait over — destroying\n");
                rel_destroy (r);
            }
            r = next_r;
            continue;
        }

        for (uint32_t seq = r->send_base; seq < r->send_next; seq++) {
            slot_t *sl = &r->sbuf[SIDX (seq, r->window)];
            if (!sl->in_use)
                continue;

            if (ms_elapsed (&sl->sent_at, &now) >= sl->rto_cur) {
                sl->retries++;
                if (sl->retries > MAX_RETRIES) {
                    fprintf (stderr,
                             "%s: no response from peer after %d retries "
                             "(seqno=%u) — giving up\n",
                             progname, MAX_RETRIES, seq);
                    rel_destroy (r);
                    goto next_conn;
                }

                /* Exponential back-off for this packet */
                sl->rto_cur = sl->rto_cur * 2;
                if (sl->rto_cur > (long)BACKOFF_CAP * r->timeout_ms)
                    sl->rto_cur = (long)BACKOFF_CAP * r->timeout_ms;

                DBG ("[TIMER] retransmit seqno=%u retry=%d next_rto=%ld\n",
                     seq, sl->retries, sl->rto_cur);
                resend_slot (r, sl);
            }
        }

        try_teardown (r);

        next_conn:
        r = next_r;
    }
}
