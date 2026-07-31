/*
 * anchor_link.h — Pi <-> nRF anchor-link transport protocol
 *
 * A versioned, length-prefixed binary framing carried over the USB CDC-ACM
 * byte stream between the DWM1001's nRF52832 anchor-radio firmware and the
 * Raspberry Pi gateway it is plugged into (ADR-049).  This is a NEW
 * cross-repo boundary: the nRF side is built in FUNDAMENTALS_UWB_FIRMWARE
 * (C, Zephyr/NCS, ADR-008), the Pi side is built in FUNDAMENTALS_ANCHOR
 * (C++, ADR-009).  Shared, dual-C/C++ header — same discipline as
 * contracts/uwb/uwb_frames.h.
 *
 * Scope: only the Pi<->nRF USB link.  It does NOT change the UWB radio wire
 * frames (contracts/uwb/uwb_frames.h, ADR-048/UWB-353) or the MQTT
 * range-report schema (contracts/mqtt/ranges.schema.json, UWB-354) — this
 * header frames how those already-defined shapes cross the USB line.
 *
 * Wire-shape changes (frame layout, enum values, protocol version) MUST be
 * made in a dedicated PR that bumps ANCHOR_LINK_PROTOCOL_VERSION.  Never
 * change the wire shape as a side-effect of another PR.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef ANCHOR_LINK_H
#define ANCHOR_LINK_H

/* C++ guard — consumable by both C (nRF firmware) and C++ (Pi gateway) */
#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h> /* size_t, offsetof */
#include <stdint.h>

/* =========================================================================
 * Protocol version — single source of truth
 *
 * Bump rules (any wire-shape change requires a dedicated PR):
 *   MAJOR — incompatible change: altered field layout, changed enum value,
 *            removed message type, renamed struct member, changed frame
 *            header shape.
 *   MINOR — backwards-compatible addition: new message type with a
 *            previously unassigned ID, new reserved field added at the end
 *            of a payload struct.
 *
 * Firmware and anchor repos pin a specific version of contracts/anchor-link/
 * (see README.md Sec Version pinning).
 * ========================================================================= */
#define ANCHOR_LINK_PROTOCOL_VERSION_MAJOR 0u
#define ANCHOR_LINK_PROTOCOL_VERSION_MINOR 4u
#define ANCHOR_LINK_PROTOCOL_VERSION       "0.4"

/* =========================================================================
 * Static assert helper (mirrors contracts/uwb/uwb_frames.h)
 * ========================================================================= */
#ifdef __cplusplus
#define ANCHOR_LINK_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define ANCHOR_LINK_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* =========================================================================
 * Frame envelope
 *
 * One `anchor_link_frame_t` = one length-prefixed frame on the CDC-ACM byte
 * stream.  CDC-ACM is a reliable, ordered byte pipe (unlike the UDP hub
 * transport in ADR-044) but it is still a raw stream with no message
 * boundaries, and a USB re-enumeration / buffer overrun can still leave a
 * receiver mid-frame.  The framing below is deliberately the same shape as
 * ADR-044's hub datagram framing (magic + version + msg_type + payload_len)
 * plus a CRC16 so a receiver can (a) resynchronise on the stream after any
 * corruption by scanning for MAGIC, and (b) reject a syntactically-plausible
 * but corrupt frame outright, rather than accepting garbage silently.
 *
 * Byte layout (all multi-byte fields little-endian, matching
 * contracts/uwb/uwb_frames.h's convention):
 *
 *   Offset  Width  Field              Notes
 *   ------  -----  -----------------  ------------------------------------
 *      0      4    Magic              ASCII "ALNK" (0x41 0x4C 0x4E 0x4B)
 *      4      1    Version Major      ANCHOR_LINK_PROTOCOL_VERSION_MAJOR
 *      5      1    Version Minor      ANCHOR_LINK_PROTOCOL_VERSION_MINOR
 *      6      1    Msg Type           anchor_link_msg_type_t
 *      7      1    Reserved           Must be 0 on TX; ignored on RX
 *      8      2    Payload Length     LE uint16, N bytes; 0 <= N <=
 *                                     ANCHOR_LINK_MAX_PAYLOAD_SIZE
 *     10      N    Payload            Msg-type-specific (see below)
 *   10+N      2    CRC16              LE uint16, CRC-16/CCITT (poly 0x1021,
 *                                     init 0xFFFF, no reflect) over bytes
 *                                     [0, 10+N) — i.e. header + payload.
 *   ------  -----
 *   12+N          Total frame size
 * ========================================================================= */

#define ANCHOR_LINK_MAGIC_0 0x41u /* 'A' */
#define ANCHOR_LINK_MAGIC_1 0x4Cu /* 'L' */
#define ANCHOR_LINK_MAGIC_2 0x4Eu /* 'N' */
#define ANCHOR_LINK_MAGIC_3 0x4Bu /* 'K' */

#define ANCHOR_LINK_HDR_SIZE 10u /* magic(4) + ver(2) + type(1) + rsvd(1) + len(2) */
#define ANCHOR_LINK_CRC_SIZE 2u
#define ANCHOR_LINK_FRAME_OVERHEAD (ANCHOR_LINK_HDR_SIZE + ANCHOR_LINK_CRC_SIZE) /* 12 */

/* Absolute byte-offset constants (for code that walks a raw stream buffer) */
#define ANCHOR_LINK_OFF_MAGIC       0u /* 4 bytes */
#define ANCHOR_LINK_OFF_VER_MAJOR   4u /* 1 byte  */
#define ANCHOR_LINK_OFF_VER_MINOR   5u /* 1 byte  */
#define ANCHOR_LINK_OFF_MSG_TYPE    6u /* 1 byte  */
#define ANCHOR_LINK_OFF_RESERVED    7u /* 1 byte  */
#define ANCHOR_LINK_OFF_PAYLOAD_LEN 8u /* 2 bytes */
#define ANCHOR_LINK_OFF_PAYLOAD     10u /* N bytes */

/*
 * anchor_link_frame_hdr_t
 *
 * Packed byte representation of the frame header (10 bytes).  All fields are
 * uint8_t / uint8_t[] — the compiler cannot insert padding, so no
 * __attribute__((packed)) is required (same discipline as uwb_frames.h).
 */
typedef struct {
    uint8_t magic[4];       /* "ALNK", see ANCHOR_LINK_MAGIC_* */
    uint8_t version_major;  /* ANCHOR_LINK_PROTOCOL_VERSION_MAJOR at TX time */
    uint8_t version_minor;  /* ANCHOR_LINK_PROTOCOL_VERSION_MINOR at TX time */
    uint8_t msg_type;       /* anchor_link_msg_type_t */
    uint8_t reserved;       /* Must be 0 on TX; ignored on RX */
    uint8_t payload_len[2]; /* LE uint16 — payload length N in bytes */
} anchor_link_frame_hdr_t;

ANCHOR_LINK_STATIC_ASSERT(sizeof(anchor_link_frame_hdr_t) == ANCHOR_LINK_HDR_SIZE,
    "anchor_link_frame_hdr_t must be exactly ANCHOR_LINK_HDR_SIZE (10) bytes");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, magic) == ANCHOR_LINK_OFF_MAGIC,
    "magic must be at byte offset 0");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, version_major) == ANCHOR_LINK_OFF_VER_MAJOR,
    "version_major must be at byte offset 4");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, version_minor) == ANCHOR_LINK_OFF_VER_MINOR,
    "version_minor must be at byte offset 5");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, msg_type) == ANCHOR_LINK_OFF_MSG_TYPE,
    "msg_type must be at byte offset 6");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, reserved) == ANCHOR_LINK_OFF_RESERVED,
    "reserved must be at byte offset 7");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_frame_hdr_t, payload_len) == ANCHOR_LINK_OFF_PAYLOAD_LEN,
    "payload_len must be at byte offset 8");

/* =========================================================================
 * Message-type registry
 *
 * Stable numeric IDs.  Once assigned, a value belongs to that message type
 * permanently — even if the message type is retired.  Never reuse an ID.
 *
 * ID ranges:
 *   0x01-0x0F  Reports, nRF -> Pi (tracking data)
 *   0x10-0x1F  Config,  Pi -> nRF (session / mode / calibration params)
 *   0x20-0x2F  Status / heartbeat, nRF -> Pi
 *   0x30-0xFF  Reserved for future use
 * ========================================================================= */
typedef enum {
    /** REPORT_DS_TWR — nRF->Pi.  Per-tag DS-TWR range report for one
     *  ranging round (ADR-048 mode = ds_twr).  Shaped to feed
     *  contracts/mqtt/ranges.schema.json's RangeRecord/AnchorRange 1:1 — see
     *  anchor_link_report_ds_twr_payload_t below. */
    ANCHOR_LINK_MSG_REPORT_DS_TWR = 0x01u,

    /** REPORT_TDOA — nRF->Pi.  Per-blink RX-timestamp record (ADR-048 mode =
     *  tdoa): tag address, blink counter, RX timestamp, plus an OPTIONAL
     *  trailing NLOS/quality block (variable-length; see
     *  anchor_link_report_tdoa_payload_t below). */
    ANCHOR_LINK_MSG_REPORT_TDOA = 0x02u,

    /** CONFIG — Pi->nRF.  Positioning mode, this anchor's own 16-bit short
     *  UWB address, session id, slot/guard params, this anchor's antenna
     *  delay, coordinator-vs-responder role, and the clock-master flag.
     *  See anchor_link_config_payload_t below. */
    ANCHOR_LINK_MSG_CONFIG = 0x10u,

    /** STATUS — nRF->Pi.  Link/firmware version + health heartbeat.  See
     *  anchor_link_status_payload_t below. */
    ANCHOR_LINK_MSG_STATUS = 0x20u,
} anchor_link_msg_type_t;

/* =========================================================================
 * REPORT_DS_TWR payload — ANCHOR_LINK_MSG_REPORT_DS_TWR (0x01)
 *
 * nRF -> Pi.  One report per completed DS-TWR tag ranging round this anchor
 * responded to (ADR-048 Sec2).  Deliberately mirrors the nested shape of
 * contracts/mqtt/ranges.schema.json's RangeRecord{tag_addr, exchange_seq,
 * ranges:[AnchorRange]} field-for-field, so the Pi (and, upstream, the hub /
 * MQTT publisher) can lift this payload into a RangeRecord with NO field
 * renaming or re-derivation:
 *
 *   RangeRecord.tag_addr      <-> anchor_link_report_ds_twr_payload_t.tag_addr
 *   RangeRecord.exchange_seq  <-> anchor_link_report_ds_twr_payload_t.exchange_seq
 *   RangeRecord.ranges[]      <-> anchor_link_report_ds_twr_payload_t.ranges[0..range_count)
 *   AnchorRange.anchor_addr   <-> anchor_link_range_entry_t.anchor_addr
 *   AnchorRange.range_mm      <-> anchor_link_range_entry_t.range_mm
 *   AnchorRange.quality       <-> anchor_link_range_entry_t.{fp_index_db,rx_power_db,nlos_suspect}
 *                                  (present iff QUALITY_PRESENT flag set)
 *   AnchorRange.valid         <-> anchor_link_range_entry_t.valid
 *
 * Calibration-phase reuse (CONFIG.phase == ANCHOR_LINK_PHASE_CALIBRATION, UWB-379/380):
 * this SAME message type, unchanged, also carries Phase-1 anchor-calibration DS-TWR
 * ranges (ADR-001 Phase-1, ADR-0042) — no separate calibration report type exists,
 * because a calibration range is field-for-field identical to a tracking range. Field
 * reinterpretation in this phase:
 *   - tag_addr        <-> the DS-TWR *initiator's* short address — a PEER ANCHOR
 *                         (anchor<->anchor ranging) or a REFERENCE TAG (tag->anchor
 *                         ranging), not necessarily a tracked tag.
 *   - ranges[].anchor_addr <-> the *reporting/responder* anchor's own short address —
 *                         same meaning as in tracking (this anchor's range to the
 *                         initiator).
 * The Pi gateway (UWB-382) distinguishes inter-anchor vs reference-tag ranges by
 * looking up tag_addr against the installation roster, not from anything on this wire
 * shape. In tracking (CONFIG.phase == ANCHOR_LINK_PHASE_TRACKING) an anchor is always a
 * DS-TWR responder and tag_addr is always a tracked tag's address, as documented above.
 *
 * A single anchor's own DS-TWR computation for a round always yields exactly
 * one AnchorRange (its own range to the tag) — current firmware always sets
 * range_count = 1.  The array (fixed max-size buffer, no flexible array
 * member — same "variable-length, no FAM" convention as
 * uwb_frames.h's uwb_track_final_payload_t) exists so the wire shape stays
 * structurally identical to RangeRecord and so a future firmware revision
 * MAY batch more than one AnchorRange per report without a protocol version
 * bump (e.g. a coordinator relaying more than one slave's range in one
 * frame).  The ACTUAL number of bytes placed on the wire is
 * ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(range_count) — only the first
 * range_count entries of ranges[] are transmitted.
 *
 * Byte layout (relative to the start of the payload):
 *
 *   Offset  Width  Field          Notes
 *   ------  -----  -------------  --------------------------------------
 *      0      2    Tag Addr       LE uint16 — RangeRecord.tag_addr
 *      2      1    Exchange Seq   RangeRecord.exchange_seq (mod 256)
 *      3      1    Range Count    N, 0 <= N <= ANCHOR_LINK_DS_TWR_MAX_RANGES
 *      4    16*N   Ranges[N]      anchor_link_range_entry_t entries
 *   ------  -----
 *    4+16*N        Total payload size (this msg type)
 *
 * Per-entry layout (anchor_link_range_entry_t, 16 bytes):
 *
 *   Offset  Width  Field           Notes
 *   ------  -----  --------------  -------------------------------------
 *      0      2    Anchor Addr     LE uint16 — AnchorRange.anchor_addr
 *      2      4    Range (mm)      LE uint32 — AnchorRange.range_mm
 *      6      4    FP Index (dB)   LE IEEE-754 binary32 — quality.fp_index_db
 *     10      4    RX Power (dB)   LE IEEE-754 binary32 — quality.rx_power_db
 *     14      1    Quality Flags   bit0 QUALITY_PRESENT, bit1
 *                                  NLOS_SUSPECT_PRESENT, bit2 NLOS_SUSPECT
 *                                  value; bits 7:3 reserved, must be 0
 *     15      1    Valid           0/1 — AnchorRange.valid
 * ========================================================================= */

#define ANCHOR_LINK_DS_TWR_MAX_RANGES 4u

/* Quality-flags bit definitions (anchor_link_range_entry_t.quality_flags) */
#define ANCHOR_LINK_QUALITY_FLAG_PRESENT       0x01u /* quality fields meaningful */
#define ANCHOR_LINK_QUALITY_FLAG_NLOS_PRESENT  0x02u /* nlos_suspect meaningful */
#define ANCHOR_LINK_QUALITY_FLAG_NLOS_SUSPECT  0x04u /* nlos_suspect value */
                                                      /* bits 7:3 reserved, must be 0 on TX */

typedef struct {
    uint8_t anchor_addr[2];  /* LE uint16 — AnchorRange.anchor_addr */
    uint8_t range_mm[4];     /* LE uint32 — AnchorRange.range_mm */
    uint8_t fp_index_db[4];  /* LE IEEE-754 binary32 — quality.fp_index_db */
    uint8_t rx_power_db[4];  /* LE IEEE-754 binary32 — quality.rx_power_db */
    uint8_t quality_flags;   /* ANCHOR_LINK_QUALITY_FLAG_* bitfield */
    uint8_t valid;           /* 0 or 1 — AnchorRange.valid */
} anchor_link_range_entry_t;

ANCHOR_LINK_STATIC_ASSERT(sizeof(anchor_link_range_entry_t) == 16u,
    "anchor_link_range_entry_t must be exactly 16 bytes");

typedef struct {
    uint8_t tag_addr[2];      /* LE uint16 — RangeRecord.tag_addr */
    uint8_t exchange_seq;     /* RangeRecord.exchange_seq (mod 256) */
    uint8_t range_count;      /* N valid entries in ranges[] */
    anchor_link_range_entry_t ranges[ANCHOR_LINK_DS_TWR_MAX_RANGES]; /* max-size staging buffer */
} anchor_link_report_ds_twr_payload_t;

#define ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE 4u /* tag_addr(2) + exchange_seq(1) + range_count(1) */

/* Actual on-wire payload size for a given range_count (0 <= n <= MAX) */
#define ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(n) \
    (ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE + (16u * (uint16_t)(n)))

#define ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE \
    ANCHOR_LINK_REPORT_DS_TWR_PAYLOAD_SIZE(ANCHOR_LINK_DS_TWR_MAX_RANGES)

ANCHOR_LINK_STATIC_ASSERT(
    offsetof(anchor_link_report_ds_twr_payload_t, ranges) == ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE,
    "ranges[] must start immediately after the fixed 4-byte header within the payload");
ANCHOR_LINK_STATIC_ASSERT(
    sizeof(anchor_link_report_ds_twr_payload_t) ==
        ANCHOR_LINK_REPORT_DS_TWR_FIXED_SIZE + (16u * ANCHOR_LINK_DS_TWR_MAX_RANGES),
    "anchor_link_report_ds_twr_payload_t size must match the fixed header + max ranges buffer");

/* =========================================================================
 * REPORT_TDOA payload — ANCHOR_LINK_MSG_REPORT_TDOA (0x02)
 *
 * nRF -> Pi.  One per-blink RX-timestamp record (ADR-048 mode = tdoa): the
 * three core fields this anchor observed for one tag blink — tag address,
 * blink counter, RX timestamp — mirroring contracts/uwb/uwb_frames.h's
 * uwb_tag_blink_payload_t identity fields plus this anchor's own DW1000
 * hardware RX timestamp of that blink, PLUS an OPTIONAL trailing
 * NLOS/quality block using the same quality-flags convention as
 * anchor_link_range_entry_t above (fp_index_db, rx_power_db, nlos_suspect —
 * the same fields contracts/mqtt/raw.schema.json's BlinkQuality carries for
 * tdoa).
 *
 * Reserved now, deliberately, rather than left for later: a strict
 * fixed-9-byte record would force a MAJOR version bump the moment tdoa
 * quality/NLOS reporting is wanted (raw.schema.json already models
 * BlinkQuality for tdoa, so this is a "when", not "if").  Gating the quality
 * block behind a presence bit costs one extra byte on the common case and
 * keeps the addition backwards- and forwards-compatible: an old decoder that
 * only understands the 10-byte fixed form can still read tag_addr /
 * blink_count / rx_ts / quality_flags from any future frame and simply
 * ignore a trailing quality block it doesn't parse (payload_len — not a
 * hardcoded constant — determines whether one was sent); a new decoder
 * degrades cleanly when quality_flags.PRESENT is clear.  ADR-003
 * offset/drift correction into the master anchor's clock domain remains a
 * downstream concern, left to the firmware/Pi consumer subissues
 * (UWB-368/371).
 *
 * Byte layout (relative to the start of the payload):
 *
 *   Offset  Width  Field           Notes
 *   ------  -----  --------------  --------------------------------------
 *      0      2    Tag Addr        LE uint16 — tag's assigned short address
 *      2      2    Blink Count     LE uint16 — matches
 *                                  uwb_tag_blink_payload_t.blink_count
 *      4      5    RX Timestamp    LE uint40 — this anchor's DW1000 hardware
 *                                  RX timestamp of the blink, DW1000 time
 *                                  units (~15.65 ps/tick, same tick
 *                                  definition as contracts/uwb/uwb_frames.h)
 *      9      1    Quality Flags   bit0 QUALITY_PRESENT, bit1 NLOS_PRESENT,
 *                                  bit2 NLOS_SUSPECT value; bits 7:3
 *                                  reserved, must be 0 on TX (same bit
 *                                  layout as anchor_link_range_entry_t)
 *     10      4    FP Index (dB)   LE IEEE-754 binary32 — wire-present iff
 *                                  QUALITY_PRESENT is set; omitted otherwise
 *     14      4    RX Power (dB)   LE IEEE-754 binary32 — wire-present iff
 *                                  QUALITY_PRESENT is set; omitted otherwise
 *   ------  -----
 *  10 or 18       Total payload size (this msg type) — 10 bytes when
 *                 QUALITY_PRESENT is clear (no trailing quality block sent),
 *                 18 bytes when set.
 * ========================================================================= */

typedef struct {
    uint8_t tag_addr[2];     /* LE uint16 */
    uint8_t blink_count[2];  /* LE uint16 */
    uint8_t rx_ts[5];        /* LE uint40, DW1000 time units */
    uint8_t quality_flags;   /* ANCHOR_LINK_QUALITY_FLAG_* bitfield */
    uint8_t fp_index_db[4];  /* LE IEEE-754 binary32; wire-present iff QUALITY_FLAG_PRESENT set */
    uint8_t rx_power_db[4];  /* LE IEEE-754 binary32; wire-present iff QUALITY_FLAG_PRESENT set */
} anchor_link_report_tdoa_payload_t; /* max-size staging buffer, no flexible array member */

/* Fixed portion always sent: tag_addr(2) + blink_count(2) + rx_ts(5) + quality_flags(1) */
#define ANCHOR_LINK_REPORT_TDOA_FIXED_SIZE 10u
#define ANCHOR_LINK_REPORT_TDOA_QUALITY_SIZE 8u /* fp_index_db(4) + rx_power_db(4) */

#define ANCHOR_LINK_REPORT_TDOA_MIN_PAYLOAD_SIZE ANCHOR_LINK_REPORT_TDOA_FIXED_SIZE
#define ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE \
    (ANCHOR_LINK_REPORT_TDOA_FIXED_SIZE + ANCHOR_LINK_REPORT_TDOA_QUALITY_SIZE)

/* Actual on-wire payload size for a given quality-present flag (0 or 1) */
#define ANCHOR_LINK_REPORT_TDOA_PAYLOAD_SIZE(quality_present) \
    (ANCHOR_LINK_REPORT_TDOA_FIXED_SIZE + ((quality_present) ? ANCHOR_LINK_REPORT_TDOA_QUALITY_SIZE : 0u))

ANCHOR_LINK_STATIC_ASSERT(
    sizeof(anchor_link_report_tdoa_payload_t) == ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE,
    "anchor_link_report_tdoa_payload_t must be exactly 18 bytes (fixed 10 + quality 8)");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_report_tdoa_payload_t, quality_flags) == 9u,
    "quality_flags must be at payload offset 9");
ANCHOR_LINK_STATIC_ASSERT(
    offsetof(anchor_link_report_tdoa_payload_t, fp_index_db) == ANCHOR_LINK_REPORT_TDOA_FIXED_SIZE,
    "fp_index_db must start immediately after the fixed 10-byte header");

/* =========================================================================
 * CONFIG payload — ANCHOR_LINK_MSG_CONFIG (0x10)
 *
 * Pi -> nRF.  Pushed at session start (and whenever the installation's
 * config changes) to tell this anchor's firmware how to run the current
 * session: positioning mode, this anchor's own short UWB address, session
 * identity, slot/guard timing, this anchor's calibrated antenna delay, and
 * its role in the current mode.
 *
 * own_anchor_addr (offset 2): the nRF needs its own registration-assigned
 * 16-bit short UWB address to populate REPORT_DS_TWR.ranges[].anchor_addr
 * (contracts/mqtt/ranges.schema.json's AnchorRange.anchor_addr) and to set
 * the MAC src_addr on the DS-TWR/TDoA frames it transmits
 * (contracts/uwb/uwb_frames.h). It is per-installation — it mirrors
 * calibration_anchor.anchor_addr the same way antenna_delay_dtu mirrors
 * calibration_anchor.antenna_delay — so it is pushed in this per-session
 * CONFIG message rather than baked into firmware or read from hardware
 * (the nRF has no other source of this value: it is assigned by the
 * cloud/control-plane calibration flow, not the radio hardware itself).
 *
 * Byte layout (relative to the start of the payload):
 *
 *   Offset  Width  Field             Notes
 *   ------  -----  ----------------  ------------------------------------
 *      0      1    Positioning Mode  anchor_link_positioning_mode_t
 *      1      1    Role              anchor_link_role_t
 *      2      2    Own Anchor Addr   LE uint16 — this anchor's registration-
 *                                    assigned 16-bit short UWB address
 *                                    (mirrors calibration_anchor.anchor_addr)
 *      4      1    Flags             bit0 CLOCK_MASTER (tdoa mode only,
 *                                    ADR-003, statically provisioned per
 *                                    ADR-011); bits 7:1 reserved, must be 0
 *      5     16    Session ID        RFC 4122 binary UUID (ADR-004/019);
 *                                    all-zero = no active session
 *     21      1    Slot Idx          This anchor's slot / response
 *                                    sub-slot index within the superframe
 *                                    or ranging round (0-based)
 *     22      1    Slot Count        Total slots / sub-slots
 *     23      2    Slot Duration us  LE uint16
 *     25      2    Guard Time us     LE uint16, inter-slot guard interval
 *     27      2    Antenna Delay     LE uint16, DW1000 time units
 *                                    (calibration_anchor.antenna_delay is
 *                                    stored in Postgres as seconds — ADR-031
 *                                    §Sec; the Pi converts
 *                                    dtu = round(seconds / 15.65e-12) before
 *                                    sending, ADR-048 §6)
 *     29      1    Phase             anchor_link_calibration_phase_t
 *                                    (0=tracking, 1=calibration).  APPENDED in
 *                                    v0.3 (UWB-379/380) — see below.  Composes
 *                                    orthogonally with Positioning Mode and
 *                                    Role: in tracking (phase=0) an anchor is
 *                                    always a DS-TWR responder (per Role); in
 *                                    calibration (phase=1) it must ALSO
 *                                    initiate anchor<->anchor DS-TWR exchanges
 *                                    (ADR-001 Phase-1, ADR-0042), regardless
 *                                    of Role.
 *     30      1    Tag Slot Count    Number of tag DS-TWR ranging rounds per
 *                                    superframe (scales with registered tag
 *                                    count, ADR-048 §2).  APPENDED in v0.4
 *                                    (UWB-385) — see below.  Distinct from
 *                                    Slot Count (offset 22), which in
 *                                    ds_twr mode is the per-round ANCHOR
 *                                    sub-slot count, not the tag-round count.
 *     31      4    Base Reply Delay  LE uint32, DW1000 time units.  Nonzero
 *                  (dtu)             base reply delay before the first anchor
 *                                    RESPONSE sub-slot of a DS-TWR round —
 *                                    the value the DS-TWR responder (UWB-384)
 *                                    consumes; single-sourced here so the
 *                                    coordinator and every responder agree
 *                                    (was Kconfig
 *                                    CONFIG_UWB_TWR_RESP_REPLY_DELAY_DTU).
 *     35      4    Poll Airtime      LE uint32.  Airtime of the broadcast
 *                  (dtu)             DS-TWR POLL frame.
 *     39      4    Final Airtime     LE uint32.  Airtime of the broadcast
 *                  (dtu)             DS-TWR FINAL frame.
 *   ------  -----
 *     43          Total payload size (this msg type), fixed
 *
 * DS-TWR superframe schedule fields (offsets 30-42, v0.4, UWB-385): the
 * DS-TWR coordinator (UWB-370) derives the runtime `ds_twr_round_schedule_t`
 * from these fields plus the already-present Slot Count / Slot Duration /
 * Guard Time (offsets 22-26), which in `ds_twr` mode carry ds_twr-specific
 * meanings distinct from their `tdoa`-mode (TDMA tag-blink) meanings — see
 * `contracts/anchor-link/README.md` §CONFIG for the full ds_twr-mode
 * semantics and the round/superframe derivation formula. In brief:
 *   - Slot Duration us (offset 23) = one anchor RESPONSE sub-slot duration.
 *   - Slot Count (offset 22)       = anchor sub-slot count per round
 *                                    (number of responders).
 *   - Tag Slot Count (offset 30)   = tag ranging rounds per superframe.
 *   round      = poll_airtime_dtu + base_reply_delay_dtu
 *                + slot_count * slot_duration_us(dtu) + final_airtime_dtu
 *                + guard_time_us(dtu)
 *   superframe = tag_slot_count * round
 *
 * NOTE (coordination with UWB-383/UWB-385): fields were appended immediately
 * after the Phase byte (offset 30+) in this additive MINOR bump. Do not
 * insert fields before Tag Slot Count or between these four fields — offsets
 * 0-29 (the stable v0.3 layout) and the struct member order through Phase
 * are unchanged.
 * ========================================================================= */

typedef enum {
    ANCHOR_LINK_POSITIONING_MODE_TDOA   = 0x00u, /* ADR-001/003 TDoA TDMA */
    ANCHOR_LINK_POSITIONING_MODE_DS_TWR = 0x01u, /* ADR-048 DS-TWR tracking */
} anchor_link_positioning_mode_t;

typedef enum {
    /** Ordinary anchor: TDoA passive RX-timestamping (tdoa mode) or DS-TWR
     *  responder only (ds_twr mode). */
    ANCHOR_LINK_ROLE_RESPONDER = 0x00u,

    /** Main anchor: TDoA clock master (tdoa mode, ADR-003) or DS-TWR
     *  coordinator/scheduler + hub (ds_twr mode, ADR-048 Sec2/Sec"Coordinator,
     *  not clock master"). */
    ANCHOR_LINK_ROLE_COORDINATOR = 0x01u,
} anchor_link_role_t;

/* Flags bit definitions (anchor_link_config_payload_t.flags) */
#define ANCHOR_LINK_CONFIG_FLAG_CLOCK_MASTER 0x01u
                                              /* bits 7:1 reserved, must be 0 on TX */

#define ANCHOR_LINK_SESSION_ID_SIZE 16u /* RFC 4122 binary UUID */

/**
 * anchor_link_calibration_phase_t — CONFIG.phase (offset 29, appended in
 * v0.3, UWB-379/380).
 *
 * Selects which operating phase this anchor is currently running, composing
 * orthogonally with anchor_link_positioning_mode_t and anchor_link_role_t:
 *
 *   - ANCHOR_LINK_PHASE_TRACKING (default, 0): Phase-2 tracking (ADR-001).
 *     The anchor is a DS-TWR responder only (ds_twr mode) or passively
 *     RX-timestamps blinks (tdoa mode) — never initiates anchor<->anchor
 *     exchanges. This is the behaviour anchor-link v0.1/v0.2 already
 *     implicitly assumed; the field is appended so it is now explicit and
 *     selectable rather than hardcoded.
 *
 *   - ANCHOR_LINK_PHASE_CALIBRATION (1): Phase-1 anchor calibration (ADR-001
 *     Phase-1, ADR-0042). The anchor MUST ALSO initiate DS-TWR exchanges
 *     against its peer anchors (in addition to responding to peers' and
 *     reference tags' exchanges) — the anchor<->anchor ranging that builds
 *     the constellation distance graph. Reuses ANCHOR_LINK_MSG_REPORT_DS_TWR
 *     unchanged for the resulting ranges; see the calibration-phase reuse
 *     note on anchor_link_report_ds_twr_payload_t above.
 */
typedef enum {
    ANCHOR_LINK_PHASE_TRACKING    = 0x00u, /* ADR-001 Phase-2: responder/passive only */
    ANCHOR_LINK_PHASE_CALIBRATION = 0x01u, /* ADR-001 Phase-1: also initiates anchor<->anchor DS-TWR */
} anchor_link_calibration_phase_t;

typedef struct {
    uint8_t positioning_mode;                    /* anchor_link_positioning_mode_t */
    uint8_t role;                                /* anchor_link_role_t */
    uint8_t own_anchor_addr[2];                   /* LE uint16 — this anchor's short UWB address */
    uint8_t flags;                                /* ANCHOR_LINK_CONFIG_FLAG_* bitfield */
    uint8_t session_id[ANCHOR_LINK_SESSION_ID_SIZE]; /* binary UUID, all-zero = none */
    uint8_t slot_idx;                             /* 0-based slot / sub-slot index */
    uint8_t slot_count;                           /* total slots / sub-slots */
    uint8_t slot_duration_us[2];                  /* LE uint16 */
    uint8_t guard_time_us[2];                     /* LE uint16 */
    uint8_t antenna_delay_dtu[2];                 /* LE uint16, DW1000 time units */
    uint8_t phase;                                /* anchor_link_calibration_phase_t — APPENDED v0.3 */
    uint8_t tag_slot_count;                       /* tag DS-TWR rounds per superframe — APPENDED v0.4 */
    uint8_t base_reply_delay_dtu[4];              /* LE uint32, DW1000 time units — APPENDED v0.4 */
    uint8_t poll_airtime_dtu[4];                  /* LE uint32, DW1000 time units — APPENDED v0.4 */
    uint8_t final_airtime_dtu[4];                 /* LE uint32, DW1000 time units — APPENDED v0.4 */
} anchor_link_config_payload_t;

#define ANCHOR_LINK_CONFIG_PAYLOAD_SIZE 43u

ANCHOR_LINK_STATIC_ASSERT(sizeof(anchor_link_config_payload_t) == ANCHOR_LINK_CONFIG_PAYLOAD_SIZE,
    "anchor_link_config_payload_t must be exactly 43 bytes");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, own_anchor_addr) == 2u,
    "own_anchor_addr must be at payload offset 2");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, flags) == 4u,
    "flags must be at payload offset 4");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, session_id) == 5u,
    "session_id must start at payload offset 5");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, slot_idx) == 21u,
    "slot_idx must be at payload offset 21");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, antenna_delay_dtu) == 27u,
    "antenna_delay_dtu must be at payload offset 27");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, phase) == 29u,
    "phase must be at payload offset 29 (appended after antenna_delay_dtu, v0.3)");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, tag_slot_count) == 30u,
    "tag_slot_count must be at payload offset 30 (appended after phase, v0.4)");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, base_reply_delay_dtu) == 31u,
    "base_reply_delay_dtu must be at payload offset 31 (v0.4)");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, poll_airtime_dtu) == 35u,
    "poll_airtime_dtu must be at payload offset 35 (v0.4)");
ANCHOR_LINK_STATIC_ASSERT(offsetof(anchor_link_config_payload_t, final_airtime_dtu) == 39u,
    "final_airtime_dtu must be at payload offset 39 (v0.4)");

/* =========================================================================
 * STATUS payload — ANCHOR_LINK_MSG_STATUS (0x20)
 *
 * nRF -> Pi.  Periodic heartbeat: firmware/link version and a coarse health
 * bitfield, so the Pi can detect a stalled/crashed/misconfigured nRF without
 * waiting for a report to go missing.
 *
 * Byte layout (relative to the start of the payload):
 *
 *   Offset  Width  Field          Notes
 *   ------  -----  -------------  ---------------------------------------
 *      0      1    FW Ver Major
 *      1      1    FW Ver Minor
 *      2      1    FW Ver Patch
 *      3      1    Health Flags   anchor_link_health_flag_t bitfield
 *      4      4    Uptime (s)     LE uint32, seconds since nRF boot
 *   ------  -----
 *      8          Total payload size (this msg type), fixed
 * ========================================================================= */

#define ANCHOR_LINK_HEALTH_FLAG_DW1000_OK        0x01u /* DW1000 responding / initialised */
#define ANCHOR_LINK_HEALTH_FLAG_SESSION_ACTIVE   0x02u /* holds a non-zero session_id from CONFIG */
#define ANCHOR_LINK_HEALTH_FLAG_ANTENNA_DELAY_SET 0x04u /* antenna_delay_dtu applied from CONFIG */
#define ANCHOR_LINK_HEALTH_FLAG_POSITIONING_ACTIVE 0x08u /* actively transmitting/responding */
                                                          /* bits 7:4 reserved, must be 0 on TX */

typedef struct {
    uint8_t fw_version_major;
    uint8_t fw_version_minor;
    uint8_t fw_version_patch;
    uint8_t health_flags;   /* ANCHOR_LINK_HEALTH_FLAG_* bitfield */
    uint8_t uptime_s[4];    /* LE uint32 */
} anchor_link_status_payload_t;

#define ANCHOR_LINK_STATUS_PAYLOAD_SIZE 8u

ANCHOR_LINK_STATIC_ASSERT(sizeof(anchor_link_status_payload_t) == ANCHOR_LINK_STATUS_PAYLOAD_SIZE,
    "anchor_link_status_payload_t must be exactly 8 bytes");

/* =========================================================================
 * Maximum frame / payload size bound
 *
 * The largest payload any current message type can produce is the
 * REPORT_DS_TWR max-range case.  CDC-ACM has no practical throughput
 * ceiling at anchor-link's rate (ADR-049 Sec2), but a static bound keeps
 * receive buffers fixed-size and lets both sides reject an implausible
 * payload_len outright instead of attempting an unbounded allocation.
 *
 * MUST-enforce rule for every decoder (firmware, Pi gateway, and the
 * contracts/anchor-link/validate.py reference implementation alike): a
 * frame whose header declares payload_len > ANCHOR_LINK_MAX_PAYLOAD_SIZE
 * MUST be rejected before the payload is copied into any fixed-size
 * receive buffer, REGARDLESS of how many bytes the transport actually
 * supplied. A "frame too short" check alone is not sufficient — an
 * attacker- or corruption-controlled payload_len that is merely large
 * (rather than simply mismatched against the bytes on hand) must not
 * reach a fixed-capacity copy.
 * ========================================================================= */
#define ANCHOR_LINK_MAX_PAYLOAD_SIZE ANCHOR_LINK_REPORT_DS_TWR_MAX_PAYLOAD_SIZE
#define ANCHOR_LINK_MAX_FRAME_SIZE (ANCHOR_LINK_FRAME_OVERHEAD + ANCHOR_LINK_MAX_PAYLOAD_SIZE)

ANCHOR_LINK_STATIC_ASSERT(ANCHOR_LINK_CONFIG_PAYLOAD_SIZE <= ANCHOR_LINK_MAX_PAYLOAD_SIZE,
    "CONFIG payload must fit within ANCHOR_LINK_MAX_PAYLOAD_SIZE");
ANCHOR_LINK_STATIC_ASSERT(ANCHOR_LINK_STATUS_PAYLOAD_SIZE <= ANCHOR_LINK_MAX_PAYLOAD_SIZE,
    "STATUS payload must fit within ANCHOR_LINK_MAX_PAYLOAD_SIZE");
ANCHOR_LINK_STATIC_ASSERT(ANCHOR_LINK_REPORT_TDOA_MAX_PAYLOAD_SIZE <= ANCHOR_LINK_MAX_PAYLOAD_SIZE,
    "REPORT_TDOA payload (with quality block) must fit within ANCHOR_LINK_MAX_PAYLOAD_SIZE");

/* =========================================================================
 * CRC16/CCITT — reference implementation
 *
 * Poly 0x1021, init 0xFFFF, no input/output reflection, no final XOR
 * ("CRC-16/CCITT-FALSE" in the catalogue sense).  Table-free bit-loop for
 * portability (no ROM table needed on the nRF, no build-time codegen).
 * Both the nRF firmware and the Pi gateway MUST use this exact
 * implementation (or a verified-equivalent table-driven one) so encode/
 * decode stay byte-compatible.  A static inline function (not just a spec
 * comment) is provided here specifically to eliminate that drift risk.
 *
 * Marked "maybe unused" so a translation unit that includes this header only
 * for the struct/constant definitions (and never calls the CRC helper) does
 * not trip -Wunused-function under -Werror (gcc does not warn on an unused
 * static inline at file scope; clang does).
 * ========================================================================= */
#if defined(__GNUC__) || defined(__clang__)
#define ANCHOR_LINK_MAYBE_UNUSED __attribute__((unused))
#else
#define ANCHOR_LINK_MAYBE_UNUSED
#endif

ANCHOR_LINK_MAYBE_UNUSED static inline uint16_t anchor_link_crc16_ccitt(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFu;
    size_t i;
    int bit;

    for (i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (bit = 0; bit < 8; bit++) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ANCHOR_LINK_H */
