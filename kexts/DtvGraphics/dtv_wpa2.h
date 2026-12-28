/*
 * The WPA2-PSK supplicant of the CYW43455 driver, for CCMP: the four-way handshake (M1 to M4)
 * and the group handshake (G1, G2), in the kernel's own code and not in the firmware's (the
 * 7.45.265 firmware of the Pi 5 has no supplicant: M/cyw43455_link.cpp join_native, "sup_wpa /
 * wsec_pmk are absent").
 *
 * It takes the 32-byte PMK and never a passphrase: the PMK is derived in user space, by the
 * tool of the user client (tools/wifi/dtv-wifi.c).  It knows nothing of the kernel: the one op
 * it has is the source of random bytes for its SNonce (IEEE 802.11-2020 §12.7, "SNonce: ... a
 * random number"), given by its caller; the AES-128 block decryption is of this file.  It
 * neither sends nor installs: process() answers what to do (an action, a reply frame to send, a
 * key to install) and the station (dtv_cyw43455.c) does it.  A frame given to process() is
 * hostile input: every length is checked before a byte is read.
 *
 * The rule of the key reinstallation attacks (Vanhoef, "Key Reinstallation Attacks", 2017,
 * the KRACKs): a key is never installed twice.  A second M3 of the same handshake is answered
 * (M4) and installs nothing; a G1 whose replay counter does not increase is dropped, and a GTK
 * that is set already is not handed out again, whatever message brings it.  M1 has no MIC, so
 * anyone can send one: each handshake draws an SNonce of its own, so that an old M1 played back
 * cannot give the old PTK again, and the key in use, its ANonce and the replay counter change
 * only when an M3 has proved that its sender knows the PMK.  The supplicant says what to set:
 * every key it hands out carries an index one above the last, and 0 is "set nothing".
 *
 * Sources:
 *   IEEE 802.11-2020: §12.7 (the pairwise key hierarchy: PRF-384 over "Pairwise key expansion"
 *        with min(AA, SPA) || max(AA, SPA) || min(ANonce, SNonce) || max(ANonce, SNonce)),
 *        §12.8 (the group key hierarchy), §11.6.6 (EAPOL-Key frames: descriptor type 2, the Key
 *        Information bits, the replay counter, the MIC over the EAPOL frame with the MIC
 *        zeroed), §12.5 (the four-way and the group handshakes), §11.6.2 (the KDEs: the GTK
 *        KDE, data type 0xdd with the OUI 00:0f:ac and the type 1).
 *   RFC 3174 (SHA-1), RFC 2104 (HMAC), RFC 3394 (the AES key wrap, its A6 integrity check),
 *   FIPS-197 (AES-128).
 *   M/   Project Malum, commit 95b707d, malum-kext/wifi_native_wpa2.cpp and .hpp, MIT, "Ported
 *        from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission", MIT:
 *        the frame's offsets and the Key Information bits, the PRF's layout, the unwrap's
 *        loop, the message types by their bits, the AES sbox.  What was changed: C11 without
 *        a class; SNonce from the ops' random source, not HMAC(PMK, a clock) as M/ does
 *        (wifi_native_wpa2.cpp arm, "Derive unpredictable 32-byte SNonce using HMAC-SHA1"); the
 *        M3's RSN IE compared with the beacon's (M/ sends it in M2 and never checks it back);
 *        the ANonce of M3 compared with M1's (M/ process_eapol, "Message 3"; kept); the replay
 *        counter strictly increasing across the handshakes (M/; kept); the key ids of ours, so
 *        that a retransmitted M3 is answered without installing again (M/ installs on every
 *        M3); the MICs compared in constant time.
 *   M/   Project Malum, commit 0f63300, malum-kext/wifi_native_wpa2.hpp, MIT: after M4 is handed
 *        to the radio, the new keys wait 150 ms (DTV_WPA2_KEY_DELAY_US) so M4 leaves unencrypted;
 *        a repeated M3 during the wait sends M4 again and starts the wait over, 600 ms in all at
 *        most (ours), and a disconnect or new join wipes the pending keys.
 */

#ifndef DTV_WPA2_H
#define DTV_WPA2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

/* clang-format off */
#define DTV_WPA2_PMK_BYTES 32u  /* IEEE 802.11-2020 §12.7: PMK, 256 bits with PSK */
#define DTV_WPA2_NONCE_BYTES 32u /* the ANonce and the SNonce, 256 bits each */
#define DTV_WPA2_PTK_BYTES 48u  /* KCK (16) || KEK (16) || TK (16), for CCMP-128 */
#define DTV_WPA2_KEY_BYTES 16u  /* a CCMP key: the TK and the GTK are 128 bits */
#define DTV_WPA2_MIC_BYTES 16u  /* the MIC of descriptor type 2: HMAC-SHA1, its first 16 bytes */
#define DTV_WPA2_REPLAY_BYTES 8u
#define DTV_WPA2_RSN_IE_MAX 257u /* an information element: id, length, at most 255 of body (M/ kRsnIeMax) */
#define DTV_WPA2_EAPOL_MAX 512u  /* an EAPOL-Key frame larger than this is refused unread (M/ "eapol_bytes > 512") */
#define DTV_WPA2_REPLY_MAX (14u + 4u + 95u + DTV_WPA2_RSN_IE_MAX) /* M/ kMaxReplyBytes = 14+4+95+kRsnIeMax */
#define DTV_WPA2_KDE_MAX 256u    /* the unwrapped key data at most (M/ aes_key_unwrap cipher_len > 256 refused) */
#define DTV_WPA2_KEY_DELAY_US 150000u /* M/0f63300 kKeyDelayUs: keys wait 150 ms so M4 leaves in the clear */
#define DTV_WPA2_KEY_WAIT_MAX_US 600000u /* and no longer than this after the first M4 (ours) */

/* The frame: an Ethernet frame (IEEE 802.3), type EAPOL (0x888e), then the EAPOL header and the
 * EAPOL-Key body (IEEE 802.11-2020 Table 12-6; the offsets are M/ build_eapol_reply). */
#define DTV_WPA2_ETH_TYPE_EAPOL 0x888eu
#define DTV_WPA2_EAPOL_TYPE_KEY 3u  /* the EAPOL type of an EAPOL-Key frame */
#define DTV_WPA2_DESC_TYPE 2u       /* the descriptor type: 2, HMAC-SHA1-128 and AES key wrap */
#define DTV_WPA2_BODY_FIXED 95u     /* the EAPOL-Key body without its key data */
#define DTV_WPA2_HDR 14u            /* the Ethernet header */
#define DTV_WPA2_EAPOL_HDR 4u       /* version, type, length */
#define DTV_WPA2_OFF_VERSION 14u
#define DTV_WPA2_OFF_TYPE 15u
#define DTV_WPA2_OFF_BODY_LEN 16u
#define DTV_WPA2_OFF_DESC_TYPE 18u
#define DTV_WPA2_OFF_KEY_INFO 19u
#define DTV_WPA2_OFF_KEY_LENGTH 21u
#define DTV_WPA2_OFF_REPLAY 23u
#define DTV_WPA2_OFF_NONCE 31u
#define DTV_WPA2_OFF_KEY_IV 63u
#define DTV_WPA2_OFF_RSC 79u
#define DTV_WPA2_OFF_MIC 95u
#define DTV_WPA2_OFF_KEY_DATA_LEN 111u
#define DTV_WPA2_OFF_KEY_DATA 113u

/* The Key Information bits (IEEE 802.11-2020 Figure 11-7; M/ process_eapol "const uint16_t
 * key_info"). */
#define DTV_WPA2_KI_KEY_DESCRIPTOR_VERSION 0x0007u
#define DTV_WPA2_KI_PAIRWISE 0x0008u
#define DTV_WPA2_KI_INSTALL 0x0040u
#define DTV_WPA2_KI_ACK 0x0080u
#define DTV_WPA2_KI_MIC 0x0100u
#define DTV_WPA2_KI_SECURE 0x0200u
#define DTV_WPA2_KI_ERROR 0x0400u
#define DTV_WPA2_KI_REQUEST 0x0800u
#define DTV_WPA2_KI_ENCRYPTED 0x1000u
#define DTV_WPA2_KI_SMK_MESSAGE 0x2000u

/* The descriptor version of WPA2-PSK: 2, HMAC-SHA1-128 for the MIC and AES key wrap for the
 * key data (IEEE 802.11-2020 Table 12-7). */
#define DTV_WPA2_KI_DESC_V2 0x0002u

/* What we send, with the descriptor version 2 in bits 2:0 (M/ build_eapol_reply calls):
 *   M2: 0x010a = desc 2 | pairwise | mic          (M/ "0x010au", the M2 call)
 *   M4: 0x030a = desc 2 | pairwise | mic | secure (M/ "0x010au | (secure ? 0x0200u : 0u)")
 *   G2: 0x0302 = desc 2 | mic | secure            (M/ "0x0302u", the G2 call) */
#define DTV_WPA2_KI_M2 (DTV_WPA2_KI_DESC_V2 | DTV_WPA2_KI_PAIRWISE | DTV_WPA2_KI_MIC)
#define DTV_WPA2_KI_M4 (DTV_WPA2_KI_DESC_V2 | DTV_WPA2_KI_PAIRWISE | DTV_WPA2_KI_MIC | DTV_WPA2_KI_SECURE)
#define DTV_WPA2_KI_G2 (DTV_WPA2_KI_DESC_V2 | DTV_WPA2_KI_MIC | DTV_WPA2_KI_SECURE)

/* The GTK KDE (IEEE 802.11-2020 §11.6.2, Table 12-5; M/ parse_gtk_kde): data type 221 (0xdd,
 * vendor specific), then the OUI 00:0f:ac, the type 1, the key id in bits 1:0 of the sixth
 * byte, a reserved byte, and the 16-byte key.  The body is 4 (OUI+type) + 1 (key id) + 1
 * (reserved) + 16 (key) = 22 bytes; with the id and length, 24.  The padding KDE the wrap's
 * RFC 3394 leaves: a type 0xdd of length 0. */
#define DTV_WPA2_KDE_TYPE_VENDOR 0xddu
#define DTV_WPA2_ELEMENT_RSN 48u /* the RSN element (IEEE 802.11-2020 Table 9-92) */
#define DTV_WPA2_KDE_GTK_OUI0 0x00u
#define DTV_WPA2_KDE_GTK_OUI1 0x0fu
#define DTV_WPA2_KDE_GTK_OUI2 0xacu
#define DTV_WPA2_KDE_GTK_TYPE 1u
#define DTV_WPA2_KDE_GTK_BODY 22u /* OUI (3) + type (1) + key id (1) + reserved (1) + key (16) */
/* clang-format on */

/* ---- What the caller supplies ------------------------------------------------------------------ */

struct dtv_wpa2;

/*
 * random_bytes fills out with n unpredictable bytes.  It answers 0, or an errno when it cannot:
 * the supplicant then refuses to run (a predictable SNonce would let a recorded handshake be
 * forged), and says so through its result.  The caller's source is the kernel's (the shell's).
 */
struct dtv_wpa2_ops {
	int (*random_bytes)(void *ctx, uint8_t *out, uint32_t n);
};

/* What the supplicant asks its caller to do with an EAPOL frame it was given. */
enum dtv_wpa2_action {
	DTV_WPA2_NONE = 0,      /* nothing: not ours, malformed, or refused */
	DTV_WPA2_SEND_M2 = 1,   /* an M1 was taken: reply holds M2, to send */
	DTV_WPA2_INSTALL_PAIRWISE = 2, /* an M3 was taken: install key (the TK), and gtk when
					 * have_gtk, then send the reply (M4) */
	DTV_WPA2_INSTALL_GROUP = 3,    /* a G1 was taken: install key (the GTK), then send G2 */
	DTV_WPA2_REPLY_ONLY = 4, /* an M3 or a G1 whose key is set already: send the reply, install
				  * nothing (key_index is 0) */
	DTV_WPA2_MIC_FAILURE = 5,      /* the first M3's MIC did not check: the PSK is wrong */
	DTV_WPA2_NO_ENTROPY = 6,       /* the random source failed: the handshake cannot start */
	DTV_WPA2_RSN_MISMATCH = 7,     /* the RSN element of M3 is not the beacon's: leave (an
					* attempt to have a weaker cipher chosen) */
};

/* What the caller learns from process().  Wiped by the caller once consumed (dtv_wpa2_result_wipe).
 *
 * An M3 can carry both the pairwise TK and a GTK (in its encrypted key data): key holds the TK
 * and gtk the GTK, with have_gtk set; a G1 carries only a GTK, in key.  key_index is of ours,
 * one above the last key this supplicant handed out; 0 means "install nothing" (a
 * retransmitted M3 or G1 is answered, the key is not set again: the KRACK rule). */
struct dtv_wpa2_result {
	enum dtv_wpa2_action action;
	uint32_t reply_len; /* the frame in reply, an Ethernet frame to the authenticator */
	uint8_t reply[DTV_WPA2_REPLY_MAX];
	uint8_t key[DTV_WPA2_KEY_BYTES]; /* the TK (pairwise) or the GTK (group) to install */
	uint8_t gtk[DTV_WPA2_KEY_BYTES]; /* the GTK of an M3 that carries one, when have_gtk */
	uint8_t rsc[DTV_WPA2_REPLAY_BYTES]; /* the receive sequence counter the GTK starts at */
	uint8_t key_id;		    /* the GTK's key id (bits 1:0 of the KDE) for the group key */
	uint8_t gtk_id;		    /* the GTK's key id when have_gtk (an M3's) */
	uint8_t key_index;	    /* of ours: one above the last key this supplicant handed out */
	uint8_t gtk_index;	    /* of ours, for the GTK of an M3, when have_gtk */
	bool have_gtk;		    /* an M3 carried a GTK in its encrypted key data */
	uint8_t eapol_version;	    /* the EAPOL version the authenticator used, answered in kind */
};

/* Keys released by dtv_wpa2_keys_tick() once DTV_WPA2_KEY_DELAY_US has elapsed after M4 was
 * handed to the radio (Project Malum, commit 0f63300, MIT).  Wiped by the caller once consumed
 * (dtv_wpa2_keys_wipe). */
struct dtv_wpa2_keys {
	bool have_tk;
	bool have_gtk;
	uint8_t tk[DTV_WPA2_KEY_BYTES];
	uint8_t gtk[DTV_WPA2_KEY_BYTES];
	uint8_t rsc[DTV_WPA2_REPLAY_BYTES];
	uint8_t key_index;
	uint8_t gtk_id;
	uint8_t gtk_index;
};

/* The state; the caller allocates it and zeroes it before dtv_wpa2_init(). */
struct dtv_wpa2 {
	const struct dtv_wpa2_ops *ops;
	void *ctx;
	bool armed;	   /* a PMK is held: the handshakes may run */
	bool handshake;	   /* an M1 was taken and M2 sent: next_ptk waits for its M3 */
	bool ptk_handed_out; /* ptk is the key in use: an M3 was taken */
	bool gtk_handed_out; /* gtk is the group key in use, from an M3 or a G1 */
	uint8_t last_key_index; /* the last key index handed out */
	uint8_t pmk[DTV_WPA2_PMK_BYTES];
	uint8_t aa[6];  /* the authenticator, the access point */
	uint8_t spa[6]; /* the supplicant, us */
	/* the handshake under way: anyone can start one, M1 has no MIC, so it is kept apart */
	uint8_t snonce[DTV_WPA2_NONCE_BYTES]; /* drawn for each handshake */
	uint8_t next_anonce[DTV_WPA2_NONCE_BYTES];
	uint8_t next_ptk[DTV_WPA2_PTK_BYTES];
	/* the keys in use */
	uint8_t anonce[DTV_WPA2_NONCE_BYTES];
	uint8_t ptk[DTV_WPA2_PTK_BYTES];
	uint8_t gtk[DTV_WPA2_KEY_BYTES];
	uint8_t gtk_key_id;
	bool have_replay; /* a replay counter was seen (an M3 or a G1 taken) */
	uint8_t last_replay[DTV_WPA2_REPLAY_BYTES];
	uint16_t rsn_ie_len;
	uint8_t rsn_ie[DTV_WPA2_RSN_IE_MAX]; /* ours, of the association request: M2 carries it */
	bool rsn_fixed; /* an M2 was built of rsn_ie: it is this association's, whatever comes */
	uint16_t beacon_ie_len;
	uint8_t beacon_ie[DTV_WPA2_RSN_IE_MAX]; /* the access point's: M3 must carry the same */
	/* Delayed key installation after M4 leaves (Project Malum, commit 0f63300, MIT): the
	 * core holds the deadline and staged keys; the shell's tick releases them at
	 * keys_deadline_us so there is no sleep in the core. */
	bool keys_pending;
	uint64_t keys_started_us; /* the first M4 */
	uint64_t keys_deadline_us;
	uint8_t pending_tk[DTV_WPA2_KEY_BYTES];
	uint8_t pending_gtk[DTV_WPA2_KEY_BYTES];
	uint8_t pending_rsc[DTV_WPA2_REPLAY_BYTES];
	uint8_t pending_key_index;
	uint8_t pending_gtk_id;
	uint8_t pending_gtk_index;
	bool pending_have_gtk;
	/* Keys already installed in the radio: never installed a second time (KRACK). */
	bool tk_installed;
	uint8_t installed_tk[DTV_WPA2_KEY_BYTES];
	bool gtk_installed;
	uint8_t installed_gtk[DTV_WPA2_KEY_BYTES];
};

/* ---- The API ------------------------------------------------------------------------------------
 */

/*
 * Keeps ops and ctx.  The caller has zeroed *s.  Returns 0, or EINVAL when the ops or its
 * random source is missing.
 */
int dtv_wpa2_init(struct dtv_wpa2 *s, const struct dtv_wpa2_ops *ops, void *ctx);

/*
 * Arms the supplicant for one association: the PMK, the authenticator's and our addresses, and
 * two RSN elements, each with its id and length, at most DTV_WPA2_RSN_IE_MAX bytes: ours, the one
 * of the association request, which M2 repeats; and the one of the beacon we joined, which M3
 * must repeat (DTV_WPA2_RSN_MISMATCH otherwise).  The random source is tried here.  Returns 0,
 * ENODEV when the random source failed (the supplicant stays unarmed: s is wiped), EINVAL for
 * an argument.  Arming again wipes what was held before.
 */
int dtv_wpa2_arm(struct dtv_wpa2 *s, const uint8_t pmk[DTV_WPA2_PMK_BYTES], const uint8_t aa[6],
		 const uint8_t spa[6], const uint8_t *rsn_ie, uint32_t rsn_ie_len,
		 const uint8_t *beacon_ie, uint32_t beacon_ie_len);

/*
 * One Ethernet frame from the authenticator (a hostile input): the EAPOL-Key frames of the two
 * handshakes are taken, everything else is refused.  On an answer with a reply, reply holds an
 * Ethernet frame to send and reply_len its length; with a key to install, key, rsc and key_id
 * hold it, and key_index is one above the last handed out: the caller installs only what it has
 * not installed (the KRACK rule).  The result is zeroed first.  Returns 0, or EINVAL when s is
 * NULL; the action says the rest.
 */
int dtv_wpa2_process(struct dtv_wpa2 *s, const uint8_t *frame, uint32_t len,
		     struct dtv_wpa2_result *result);

/*
 * Gives the supplicant the RSN element that the firmware really sent in the association
 * request, in place of ours: M2 repeats it.  A router refuses an M2 whose element is not the
 * request's, bit for bit (Pectin, commit dbb7979, MIT).  Only while armed and before the first
 * M2: one may be built again for a handshake that starts anew, and repeats the same element.
 * The beacon's element, which M3 is checked against, is another one and is not touched.
 * Returns 0, EINVAL for an argument (s NULL, a length of 0 or over DTV_WPA2_RSN_IE_MAX) and
 * when it is too late.
 */
int dtv_wpa2_set_rsn(struct dtv_wpa2 *s, const uint8_t *rsn_ie, uint32_t rsn_ie_len);

/* Wipes PMK, PTK, GTK, the nonces, the replay counter and the RSN element, and disarms. */
void dtv_wpa2_reset(struct dtv_wpa2 *s);

/* Wipes a result: the caller's duty once it has sent the reply and installed the key. */
void dtv_wpa2_result_wipe(struct dtv_wpa2_result *r);

/*
 * Stages the keys of a DTV_WPA2_INSTALL_PAIRWISE result to be installed DTV_WPA2_KEY_DELAY_US
 * after now_us, when M4 has been handed to the radio (Project Malum, commit 0f63300, MIT).
 * Never schedules a pairwise key already installed (KRACK).  Returns true when keys are waiting
 * to be installed.
 */
bool dtv_wpa2_schedule_keys(struct dtv_wpa2 *s, const struct dtv_wpa2_result *r, uint64_t now_us);

/*
 * M4 was handed to the radio again, for an M3 that came again: the keys that wait, if any, wait
 * DTV_WPA2_KEY_DELAY_US from now, and DTV_WPA2_KEY_WAIT_MAX_US from the first M4 at most.  An
 * access point that lost the first M4 asks again after 100 ms: without this the second would
 * have only 50 ms to leave.
 */
void dtv_wpa2_keys_again(struct dtv_wpa2 *s, uint64_t now_us);

/*
 * Called by the shell's tick at now_us: when keys are waiting and their deadline has come,
 * copies the keys to install into *out, marks them installed, wipes the staging
 * state, and returns true.  Returns false before the deadline or when nothing waits.
 */
bool dtv_wpa2_keys_tick(struct dtv_wpa2 *s, uint64_t now_us, struct dtv_wpa2_keys *out);

/* Records a group key installed directly (from G1), so it is never installed a second time. */
void dtv_wpa2_note_gtk_installed(struct dtv_wpa2 *s, const uint8_t gtk[DTV_WPA2_KEY_BYTES]);

/* Whether keys are staged and waiting for their deadline. */
bool dtv_wpa2_keys_pending(const struct dtv_wpa2 *s);

/* The microsecond deadline at which pending keys become due (0 when none wait). */
uint64_t dtv_wpa2_keys_deadline(const struct dtv_wpa2 *s);

/* Wipes a dtv_wpa2_keys struct after the caller has installed its keys. */
void dtv_wpa2_keys_wipe(struct dtv_wpa2_keys *k);

/* Whether the supplicant holds a PMK (the handshakes may run). */
bool dtv_wpa2_armed(const struct dtv_wpa2 *s);

/* Whether an M1 was taken and the PTK derived, the M4 not yet sent. */
bool dtv_wpa2_in_handshake(const struct dtv_wpa2 *s);

/* The primitives, for the tests (RFC 3174, 2104, 3394 and the PRF of IEEE 802.11-2020 §12.7). */
void dtv_wpa2_sha1(const uint8_t *data, uint32_t len, uint8_t out[20]);
void dtv_wpa2_hmac_sha1(const uint8_t *key, uint32_t key_len, const uint8_t *data, uint32_t len,
			uint8_t out[20]);
/* PRF-384: the pairwise transient key of a PMK and the two nonces and addresses (§12.7). */
void dtv_wpa2_ptk(const uint8_t pmk[DTV_WPA2_PMK_BYTES], const uint8_t aa[6], const uint8_t spa[6],
		  const uint8_t anonce[DTV_WPA2_NONCE_BYTES], const uint8_t snonce[DTV_WPA2_NONCE_BYTES],
		  uint8_t ptk[DTV_WPA2_PTK_BYTES]);
/* AES-128 block decryption (FIPS-197); answers false on a NULL argument. */
bool dtv_wpa2_aes128_decrypt(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
/* The AES key unwrap of RFC 3394: cipher_len a multiple of 8, 24 at least, 256 at most;
 * answers false when the integrity check (the A6 words) fails or a length is wrong.
 * plain_cap limits the plain text; *plain_len holds its length on success. */
bool dtv_wpa2_key_unwrap(const uint8_t kek[16], const uint8_t *cipher, uint32_t cipher_len,
			 uint8_t *plain, uint32_t plain_cap, uint32_t *plain_len);

#if defined(__cplusplus)
}
#endif

#endif /* DTV_WPA2_H */
