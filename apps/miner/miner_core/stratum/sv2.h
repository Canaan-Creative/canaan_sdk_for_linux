/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026, Pavlenex
 *
 * For the licensing terms, see the LICENSE file (MIT License).
 *
 * NO WARRANTY. The Software is provided "AS IS", without warranty of any kind, express or
 * implied, including but not limited to the warranties of merchantability, fitness for a
 * particular purpose and non-infringement. In no event shall the authors or copyright
 * holders be liable for any claim, damages or other liability arising from, out of or in
 * connection with the Software or the use or other dealings in the Software.
 */

/*
 * Stratum V2 Mining Protocol Extended Channel client state machine.
 * Pure protocol logic (no sockets or threads); driven by sv2_net.c.
 */
#ifndef SV2_H
#define SV2_H

#include <stddef.h>
#include <stdint.h>

#include <sv2_ffi.h>

#define SV2_PROTO_MINING 0u
#define SV2_VERSION      2u

/* SetupConnection client flags (Mining Protocol) */
#define SV2_FLAG_REQUIRES_STANDARD_JOBS   (1u << 0)
#define SV2_FLAG_REQUIRES_WORK_SELECTION  (1u << 1)
#define SV2_FLAG_REQUIRES_VERSION_ROLLING (1u << 2)

/* SetupConnection.Success server flags (Mining Protocol) */
#define SV2_SRV_FLAG_REQUIRES_FIXED_VERSION     (1u << 0)
#define SV2_SRV_FLAG_REQUIRES_EXTENDED_CHANNELS (1u << 1)

/* BIP-320 general-purpose version-rolling bits (13..28) */
#define SV2_VERSION_MASK_MAX 0x1fffe000u

#define SV2_MIN_EXTRANONCE_SIZE 4u /* requested rollable extranonce bytes */
#define SV2_XNONCE_MAX          32 /* SV2 spec maximum extranonce bytes */
#define SV2_XNONCE1_HEX_MAX     (SV2_XNONCE_MAX * 2 + 1)
#define SV2_MAX_MERKLE          32 /* merkle branches per job, count */
#define SV2_FUTURE_JOBS_MAX     16 /* cached future jobs awaiting SetNewPrevHash */
#define SV2_INFLIGHT_MAX        64 /* tracked in-flight share submits */
#define SV2_ERR_MAX             96 /* pool error / close reason text, bytes */

typedef enum {
    SV2_INIT = 0,
    SV2_SETUP_SENT,
    SV2_SETUP_OK,
    SV2_OPEN_SENT,
    SV2_OPEN,
    SV2_MINING,
} sv2_state;

typedef struct {
    int      in_use;
    uint32_t seq_order;
    uint32_t job_id;
    uint32_t version;
    int      version_rolling_allowed;
    char     xnonce1[SV2_XNONCE1_HEX_MAX];
    uint8_t  merkle_path_count;
    uint8_t *merkle_path;
    uint8_t *coinbase_prefix;
    uint32_t coinbase_prefix_len;
    uint8_t *coinbase_suffix;
    uint32_t coinbase_suffix_len;
} sv2_future_job;

/* Active SV2 extended job converted to hex fields for core_miner / work.c */
typedef struct {
    uint32_t job_id;
    char     job_id_str[16];
    char     prevhash[65]; /* SV1 word-swapped hex for work.c */
    char     version[16];  /* hex */
    char     nbits[16];    /* hex */
    char     ntime[16];    /* hex */
    char     xnonce1[SV2_XNONCE1_HEX_MAX];
    int      xnonce2_size;
    uint32_t version_mask;
    uint8_t  target_be[32]; /* exact 256-bit big-endian share target */
    double   difficulty;
    char    *coinb1;
    char    *coinb2;
    char    *merkle[SV2_MAX_MERKLE];
    size_t   n_merkle;
    int      clean_jobs;
} sv2_job;

typedef struct {
    uint32_t seq_num;
    double   diff;
    int      active;
} sv2_inflight_entry;

typedef enum {
    SV2_EV_NONE = 0,
    SV2_EV_SETUP_OK,
    SV2_EV_CHANNEL_OPEN,
    SV2_EV_JOB,
    SV2_EV_SET_TARGET,
    SV2_EV_SET_EXTRANONCE_PREFIX,
    SV2_EV_SUBMIT_SUCCESS,
    SV2_EV_SUBMIT_ERROR,
    SV2_EV_CLOSE_CHANNEL,
    SV2_EV_RECONNECT,
    SV2_EV_ERROR,
} sv2_event_type;

typedef struct {
    sv2_event_type type;
    uint32_t       seq_num;        /* last_sequence_number or rejected sequence_number */
    uint32_t       accepted_count; /* SubmitShares.Success new_submits_accepted_count */
    uint64_t       shares_sum;     /* SubmitShares.Success new_shares_sum */
    double         tracked_diff;   /* tracked diff of acknowledged/rejected share(s) */
    uint32_t       err_flags;      /* SetupConnection.Error flags */
    const char    *err_msg;        /* backed by sv2_client.err_msg */
} sv2_event;

typedef struct {
    sv2_state          state;
    uint32_t           next_req_id;
    uint32_t           open_req_id;
    uint32_t           channel_id;
    uint32_t           group_channel_id;
    int                has_group;
    uint32_t           client_flags;
    uint32_t           server_flags;
    int                no_vroll;       /* input: omit REQUIRES_VERSION_ROLLING */
    int                retry_no_vroll; /* output: server refused REQUIRES_VERSION_ROLLING */
    int                version_rolling;
    uint8_t            target_le[32];
    uint8_t            target_be[32];
    double             difficulty;
    uint8_t            xnonce_prefix[SV2_XNONCE_MAX];
    size_t             xnonce_prefix_len;
    char               xnonce1[SV2_XNONCE1_HEX_MAX];
    int                xnonce2_size;
    int                has_tip;
    int                clean_next_job; /* latched when SetNewPrevHash has no cached future job */
    uint8_t            tip_prev_hash[32];
    uint32_t           tip_nbits;
    uint32_t           tip_ntime;
    sv2_future_job     future_jobs[SV2_FUTURE_JOBS_MAX];
    uint32_t           future_age;
    sv2_job            job;
    int                has_job;
    sv2_inflight_entry inflight[SV2_INFLIGHT_MAX];
    uint32_t           accepted;
    uint32_t           rejected;
    uint32_t           stale;
    char               err_msg[SV2_ERR_MAX];
} sv2_client;

void   sv2_init(sv2_client *c);
void   sv2_free(sv2_client *c);
int    sv2_session_established(const sv2_client *c);
double sv2_target_le_to_be_and_diff(const uint8_t target_le[32], uint8_t target_be[32]);
void   sv2_prevhash_to_sv1_hex(const uint8_t prev_hash[32], char out[65]);
void   sv2_build_setup_connection(sv2_client *c, Sv2FfiMessage *m, const char *host, uint16_t port,
          const char *vendor, const char *hw_ver, const char *fw_ver, const char *dev_id);
void   sv2_build_open_extended(sv2_client *c, Sv2FfiMessage *m, const char *user,
          float nominal_hash_rate, uint16_t min_extranonce_size);
void   sv2_track_submit(sv2_client *c, uint32_t seq_num, double diff);
void   sv2_untrack_submit(sv2_client *c, uint32_t seq_num);
uint32_t sv2_clear_inflight(sv2_client *c, double *diff_out);
int      sv2_handle_msg(sv2_client *c, const Sv2FfiMessage *m, sv2_event *ev);

#endif /* SV2_H */
