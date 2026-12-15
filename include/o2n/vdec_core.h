#pragma once

/*
 * The Switch 2 SDK's video decoder protocol (nn::codec Vp8 / Vp9 / H264 /
 * Av1Decoder), as the runtime serves it (src/runtime/vdec.c): the portable
 * part, without locks, memory or codecs.
 *
 * The protocol, read by nxnative from the SDK's implementation (sdk 20.5,
 * dm/host/hle_codec_video.c, MIT; ported from there):
 *   - the client registers output buffers under indices; registering gives
 *     a buffer to the decoder to fill and makes it acquirable at once (a
 *     queue of O2N_VD_FIFO), with a sync handle that is reached when a
 *     picture lands in it, as after a Release. The SDK's movie player
 *     registers, acquires, arms a sync point event and starts the decoder
 *     with no Release in between: a handle reached at once would let its
 *     output thread ask an empty buffer for its picture after Start (3604),
 *     and the player would then read a frame it never got (the decoder logs
 *     such early reads);
 *   - Acquire takes the oldest acquirable index and its sync handle
 *     (O2N_VD_RC_NONE when there is none);
 *   - Release gives the buffer to the decoder to fill and makes it
 *     acquirable again at once, under a new generation: its sync handle is
 *     reached when the decoder has put a picture (or the end of the stream)
 *     into it. Buffers are filled in the order they were registered or
 *     released. A buffer's generation only grows (never 0 once registered);
 *   - Submit takes one packet with its time and end-of-stream flag, or
 *     refuses it (O2N_VD_RC_BUSY) once O2N_VD_HOLD packets and pictures
 *     wait;
 *   - the submission-ready event goes down once O2N_VD_READY packets and
 *     pictures wait, and comes up when a packet was taken below that, or
 *     when room came back (not at every release: a client may count each
 *     signal as one packet it can send).
 *
 * The runtime keeps fewer decoded pictures waiting than nxnative
 * (O2N_VD_PICS, not O2N_VD_HOLD): each is a whole NV12 picture. The rest of
 * the queue holds packets, which are small, so the event and the refusals
 * are unchanged.
 *
 * Pictures are the caller's, named by a number (o2n_vd_take / o2n_vd_done):
 * the core moves them from the waiting list into buffers and hands back the
 * ones it drops, for the caller to reuse.
 */

#include <stdbool.h>
#include <stdint.h>

#define O2N_VD_BUFS 32
#define O2N_VD_FIFO 8
#define O2N_VD_READY 4
#define O2N_VD_HOLD 12
#define O2N_VD_PICS 4
#define O2N_VD_NO_PIC 0xffffffffu

/* nn::codec results (module 111). */
#define O2N_VD_RC(desc) (((uint32_t)(desc) << 9) | 111u)
#define O2N_VD_RC_BAD_ARG O2N_VD_RC(2004) /* nxnative's answer to an unknown decoder or index */
#define O2N_VD_RC_BUSY O2N_VD_RC(3603)    /* the decoder cannot take the packet now */
#define O2N_VD_RC_NONE O2N_VD_RC(3604)    /* no buffer to acquire, or no picture in it yet */

/* What the caller does with the submission-ready event. */
enum {
    O2N_VD_EV_KEEP = 0,
    O2N_VD_EV_SIGNAL = 1,
    O2N_VD_EV_CLEAR = 2,
};

typedef struct {
    bool reg, filled, eos;
    uint32_t gen, filled_gen;
    uint16_t w, h;
    int64_t ts;
    uint32_t pic;        /* the picture in it, or O2N_VD_NO_PIC */
    uint32_t pool, pidx; /* the client's image pool and its image (the caller's numbers) */
} O2nVdBuf;

typedef struct {
    uint32_t pic;
    uint16_t w, h;
    int64_t ts;
    bool eos;
} O2nVdHeld;

typedef struct {
    int64_t ts;
    uint64_t size;
    bool eos;
} O2nVdPacket;

typedef struct {
    O2nVdBuf buf[O2N_VD_BUFS];
    uint32_t fifo[O2N_VD_FIFO], fhead, fcount; /* acquirable */
    uint32_t pend[O2N_VD_BUFS], phead, pcount; /* released, waiting for a picture */
    O2nVdHeld held[O2N_VD_PICS];
    uint32_t nheld;
    bool eos_pending;
    /* Packets taken and not yet decoded. Packet k of the queue is in the
       caller's input slot (qhead + k) % O2N_VD_HOLD. */
    O2nVdPacket q[O2N_VD_HOLD];
    uint32_t qhead, qcount;
    bool busy;       /* a packet is being decoded */
    uint32_t epoch;  /* counts Stop / Flush: pictures of an older packet are dropped */
    bool reopen;     /* a Stop / Flush came: a new codec state before the next packet */
    uint64_t submits, pictures;
    uint32_t refused;
} O2nVdCore;

/* Buffers a call filled (for the sync point events waiting on them). */
typedef struct {
    uint32_t idx[O2N_VD_BUFS];
    uint32_t n;
} O2nVdFilled;

/* Pictures a call let go of (the caller reuses them). */
typedef struct {
    uint32_t pic[O2N_VD_BUFS + O2N_VD_PICS + 1];
    uint32_t n;
} O2nVdDropped;

void o2n_vd_init(O2nVdCore *c);
/* Packets waiting, the one being decoded and pictures waiting for a buffer. */
int o2n_vd_pending(const O2nVdCore *c);

/* Register: 0, or O2N_VD_RC_BAD_ARG. *fifo_full: the index could not be
   made acquirable (logged by the caller). A picture the buffer still held
   goes to drop; a waiting picture may go into it at once (filled). *ev: the
   event action. */
uint32_t o2n_vd_register(O2nVdCore *c, uint32_t i, uint32_t pool, uint32_t pidx, bool *fifo_full,
                         O2nVdFilled *filled, O2nVdDropped *drop, int *ev);
uint32_t o2n_vd_unregister(O2nVdCore *c, uint32_t i, O2nVdDropped *drop);
/* Stop or Flush: packets, waiting pictures and a pending end of stream are
   dropped; the decoder starts over at the next key frame. Returns the event
   action. */
int o2n_vd_reset(O2nVdCore *c, O2nVdDropped *drop);
/* Start: the event comes up if there is room, whatever became of earlier
   signals (nxnative found a player that clears the one Initialize gave and
   then waits for a new one). */
int o2n_vd_start(const O2nVdCore *c);
/* Submit: 0 with *slot the input slot to copy the packet into, or
   O2N_VD_RC_BUSY. *ev: the event action. */
uint32_t o2n_vd_submit(O2nVdCore *c, uint64_t size, int64_t ts, bool eos, uint32_t *slot,
                       int *ev);
uint32_t o2n_vd_acquire(O2nVdCore *c, uint32_t *idx, uint32_t *gen);
/* Release: 0 or O2N_VD_RC_BAD_ARG (index not registered). */
uint32_t o2n_vd_release(O2nVdCore *c, uint32_t i, O2nVdFilled *filled, O2nVdDropped *drop,
                        int *ev);
uint32_t o2n_vd_props(const O2nVdCore *c, uint32_t i, uint16_t *w, uint16_t *h, int64_t *ts,
                      bool *eos);
/* Whether a sync handle (index, generation) is reached: its buffer holds
   the picture of that registration or release. An index out of range reads
   as reached; a buffer unregistered since is never filled. */
bool o2n_vd_sync_reached(const O2nVdCore *c, uint32_t i, uint32_t gen);

/* Worker: takes the next packet when there is room for its picture. */
bool o2n_vd_take(O2nVdCore *c, uint32_t *slot, O2nVdPacket *p, uint32_t *epoch, bool *reopen);
/* Worker: the packet taken under epoch is done; pic is its picture (w × h)
   or O2N_VD_NO_PIC. */
int o2n_vd_done(O2nVdCore *c, uint32_t epoch, uint32_t pic, uint16_t w, uint16_t h, int64_t ts,
                bool eos, O2nVdFilled *filled, O2nVdDropped *drop);
