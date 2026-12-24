// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace tests of the driver's own control packet, bond, write size and CDB
 * code. tests/offline.py cuts those functions out of targetdm.c into
 * extracted.h; nothing here is a copy of them. Only split_piece() mirrors two
 * lines of tdm_request(), and offline.py checks those lines are still there.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef struct { u8 b[16]; } uuid_t;

#define BIT(n) (1U << (n))
#define U32_MAX UINT32_MAX
#define fallthrough __attribute__((fallthrough))
#define UUID_INIT(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7) \
	{{ (a) >> 24, (a) >> 16 & 0xff, (a) >> 8 & 0xff, (a) & 0xff, (b) >> 8, (b) & 0xff, \
	   (c) >> 8, (c) & 0xff, d0, d1, d2, d3, d4, d5, d6, d7 }}
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define round_down(x, y) ((x) - (x) % (y))
#define upper_32_bits(x) ((u32)((x) >> 32))
#define lower_32_bits(x) ((u32)(x))
#define div_u64(a, b) ((a) / (b))
#define dev_err(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))

static bool uuid_equal(const uuid_t *a, const uuid_t *b)
{
	return !memcmp(a, b, sizeof(*a));
}

static void put_unaligned_be16(u32 v, u8 *p) { p[0] = v >> 8; p[1] = v; }
static void put_unaligned_be32(u32 v, u8 *p) { put_unaligned_be16(v >> 16, p); put_unaligned_be16(v, p + 2); }
static void put_unaligned_be64(u64 v, u8 *p) { put_unaligned_be32(v >> 32, p); put_unaligned_be32(v, p + 4); }
static u32 be16(const u8 *p) { return p[0] << 8 | p[1]; }
static u32 be32(const u8 *p) { return be16(p) << 16 | be16(p + 2); }
static u64 be64(const u8 *p) { return (u64)be32(p) << 32 | be32(p + 4); }

enum { TB_CFG_PKG_XDOMAIN_REQ = 13, TB_CFG_PKG_XDOMAIN_RESP = 14 };
enum { REQ_OP_READ, REQ_OP_WRITE, REQ_OP_FLUSH, REQ_OP_DISCARD };

struct tb_xdomain { u64 route; const uuid_t *local_uuid, *remote_uuid; };
struct tb_service { int dev; struct tb_xdomain *xd; };
struct session { u32 frame_size, block_size, max_frames; };
struct request { int op; u64 pos; u32 bytes; };

#define tb_service_parent(svc) ((svc)->xd)
#define req_op(rq) ((rq)->op)
#define blk_rq_pos(rq) ((rq)->pos)
#define blk_rq_bytes(rq) ((rq)->bytes)

static bool writable = true;
static unsigned int max_write_kib = 1024;

/* What the stubbed transport saw and what it answers. */
static u8 sent[128];
static size_t sent_bytes;
static int sent_type, reply_type, transport_error;
static const void *reply_template;

/* The bond tests script a run of answers and keep every request. */
struct step { int error; const void *reply; };
static const struct step *steps;
static unsigned int step_count, requests, sleeps, widened, narrowed;
static u8 log_sent[16][64];
static size_t log_bytes[16];
static int widen_result;

static void msleep(unsigned int ms) { (void)ms; sleeps++; }

static int tb_xdomain_lane_bonding_enable(struct tb_xdomain *xd)
{
	(void)xd;
	widened++;
	return widen_result;
}

static void tb_xdomain_lane_bonding_disable(struct tb_xdomain *xd) { (void)xd; narrowed++; }

static int tb_xdomain_request(struct tb_xdomain *xd, const void *request, size_t bytes,
			      int type, void *reply, size_t reply_bytes, int rtype, int ms)
{
	(void)xd; (void)ms;
	if (steps) {
		const struct step *step = &steps[requests < step_count ? requests : step_count - 1];

		if (requests < 16) {
			memcpy(log_sent[requests], request, bytes);
			log_bytes[requests] = bytes;
		}
		requests++;
		sent_type = type;
		reply_type = rtype;
		if (!step->error)
			memcpy(reply, step->reply, reply_bytes);
		return step->error;
	}
	memcpy(sent, request, bytes);
	sent_bytes = bytes;
	sent_type = type;
	reply_type = rtype;
	if (transport_error)
		return transport_error;
	memcpy(reply, reply_template, reply_bytes);
	return 0;
}

#include "extracted.h"

static int failures, checks;

#define CHECK(cond) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
	} \
} while (0)

static const uuid_t local = {{ 1, 2, 3 }}, remote = {{ 9, 8, 7 }};
static struct tb_xdomain xd = { 0x0000000100000003ULL, &local, &remote };
static struct tb_service svc = { 0, &xd };

static struct tdm_control answer(u32 op, u32 id, u32 words)
{
	struct tdm_control r = { .length = words, .protocol = utdm_uuid,
				 .initiator = local, .target = remote, .op = op, .id = id };
	return r;
}

static int ask(u32 op, u32 id, u32 hop, struct tdm_control *template, struct tdm_control *sent_req)
{
	struct tdm_control reply;
	int ret;

	reply_template = template;
	memset(sent, 0xee, sizeof(sent));
	ret = exchange(&svc, id, op, hop, &reply);
	memset(sent_req, 0, sizeof(*sent_req));
	memcpy(sent_req, sent, min(sent_bytes, sizeof(*sent_req)));
	return ret;
}

/* Apple's builders: AppleUTDMControlCommand, lengths at 0xb619, 0xb443, 0xb9dd, 0xb0a6. */
static void test_requests(void)
{
	struct tdm_control r, q;

	r = answer(TDM_NEW_LOGIN_REPLY, 7, 0x15);
	CHECK(ask(TDM_NEW_LOGIN, 7, 8, &r, &q) == 0);
	CHECK(sent_bytes == 96 && q.length == 0x15);
	CHECK(q.op == 10 && q.id == 7);
	CHECK(q.args[0] == 0 && q.args[1] == 8 && q.args[2] == 3);
	CHECK(!q.args[3] && !q.args[4] && !q.args[5] && !q.args[6]);
	CHECK(q.route_hi == 1 && q.route_lo == 3);
	CHECK(uuid_equal(&q.protocol, &utdm_uuid) && uuid_equal(&q.initiator, &local) &&
	      uuid_equal(&q.target, &remote));
	CHECK(sent_type == TB_CFG_PKG_XDOMAIN_REQ && reply_type == TB_CFG_PKG_XDOMAIN_RESP);
	CHECK(TDM_INITIATOR_CAPS == 3 && TDM_CAP_NO_E2E == 1 && TDM_CAP_FRAME_4K == 2);

	r = answer(TDM_LOGIN_REPLY, 1, 0x10);
	CHECK(ask(TDM_LOGIN, 1, 8, &r, &q) == 0);
	CHECK(sent_bytes == 76 && q.length == 0x10 && q.op == 0);
	CHECK(q.args[0] == 0 && q.args[1] == 8);

	r = answer(TDM_CONFIRM, 2, 0x11);
	CHECK(ask(TDM_ALLOCATE, 2, 9, &r, &q) == 0);
	CHECK(sent_bytes == 80 && q.length == 0x11 && q.op == 5);
	CHECK(q.args[0] == 0 && q.args[1] == 0 && q.args[2] == 9);

	r = answer(TDM_MGMT_ACK, 3, 0xe);
	CHECK(ask(TDM_LOGOUT, 3, 0, &r, &q) == 0);
	CHECK(sent_bytes == 68 && q.length == 0xe && q.op == 2);
	CHECK(ask(TDM_RESET, 3, 0, &r, &q) == 0);
	CHECK(sent_bytes == 68 && q.length == 0xe && q.op == 3);
}

static void test_replies(void)
{
	struct tdm_control r, q;

	/* The longest reply the structure holds, which is what a revision 2 target sends. */
	r = answer(TDM_NEW_LOGIN_REPLY, 1, 0x15);
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == 0);
	r.length = 0x16;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);
	r.length = 0x10;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);
	r = answer(TDM_CONFIRM, 1, 0x10);
	CHECK(ask(TDM_ALLOCATE, 1, 9, &r, &q) == -EPROTO);
	r = answer(TDM_STATUS, 1, 0xf);
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == 0);
	r.length = 0xe;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);

	/* A reply to an earlier request is not this one's. */
	r = answer(TDM_NEW_LOGIN_REPLY, 4, 0x15);
	CHECK(ask(TDM_NEW_LOGIN, 5, 8, &r, &q) == -EAGAIN);

	r = answer(TDM_NEW_LOGIN_REPLY, 1, 0x15);
	r.protocol.b[0] ^= 1;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);
	r = answer(TDM_NEW_LOGIN_REPLY, 1, 0x15);
	r.target.b[3] ^= 1;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);
	r = answer(TDM_NEW_LOGIN, 1, 0x15);
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -EPROTO);

	r = answer(TDM_NEW_LOGIN_REPLY, 1, 0x15);
	transport_error = -ETIMEDOUT;
	CHECK(ask(TDM_NEW_LOGIN, 1, 8, &r, &q) == -ETIMEDOUT);
	transport_error = 0;
}

static struct link_message link_reply(u32 op, u32 status, u8 target_width)
{
	struct link_message r = { .protocol = link_uuid, .op = op, .status = status };

	if (op == LINK_STATUS_REPLY) {
		r.supported_width = 3;
		r.target_width = target_width;
		r.supported_speed = 8;
		r.target_speed = 8;
	}
	return r;
}

static int bond_with(const struct step *script, unsigned int count, int result)
{
	int ret;

	steps = script;
	step_count = count;
	requests = sleeps = widened = narrowed = 0;
	memset(log_sent, 0xee, sizeof(log_sent));
	widen_result = result;
	ret = bond_link(&svc);
	steps = NULL;
	return ret;
}

#define BOND(result, ...) ({ \
	const struct step script[] = { __VA_ARGS__ }; \
	bond_with(script, sizeof(script) / sizeof(*script), result); })

/* tb_xdp_fill_header() and struct tb_xdp_link_state_change of Linux 7.3.7, as bytes. */
static void test_bond_packets(void)
{
	static const u8 protocol[16] = { 0xb6, 0x38, 0xd7, 0x0e, 0x42, 0xff, 0x40, 0xbb,
					 0x97, 0xc2, 0x90, 0xe2, 0xc0, 0xb2, 0xff, 0x07 };
	struct link_message single = link_reply(LINK_STATUS_REPLY, 0, 1);
	struct link_message dual = link_reply(LINK_STATUS_REPLY, 0, 3);
	struct link_message taken = link_reply(LINK_CHANGE_REPLY, 0, 0);
	u32 word[9];

	CHECK(sizeof(struct link_message) == 40 && offsetof(struct link_message, status) == 32);
	CHECK(offsetof(struct link_message, supported_width) == 36 &&
	      offsetof(struct link_message, target_width) == 37 &&
	      offsetof(struct link_message, supported_speed) == 38 &&
	      offsetof(struct link_message, target_speed) == 39);

	CHECK(BOND(0, { 0, &single }, { 0, &taken }, { 0, &dual }) == 0);
	CHECK(requests == 3 && widened == 1 && !narrowed && !sleeps);
	CHECK(sent_type == TB_CFG_PKG_XDOMAIN_REQ && reply_type == TB_CFG_PKG_XDOMAIN_RESP);

	memcpy(word, log_sent[0], sizeof(word));
	CHECK(log_bytes[0] == 32 && word[0] == 1 && word[1] == 3 && word[2] == 5 && word[7] == 15);
	CHECK(!memcmp(log_sent[0] + 12, protocol, 16));
	memcpy(word, log_sent[1], sizeof(word));
	CHECK(log_bytes[1] == 36 && word[0] == 1 && word[1] == 3 && word[2] == 6 && word[7] == 17);
	CHECK(!memcmp(log_sent[1] + 12, protocol, 16));
	/* Both lanes, the speed the target reported, reserved bytes clear. */
	CHECK(word[8] == 0x0803);
	memcpy(word, log_sent[2], sizeof(word));
	CHECK(log_bytes[2] == 32 && word[2] == 5 && word[7] == 15);
}

static void test_bond_answers(void)
{
	struct link_message single = link_reply(LINK_STATUS_REPLY, 0, 1);
	struct link_message dual = link_reply(LINK_STATUS_REPLY, 0, 3);
	struct link_message taken = link_reply(LINK_CHANGE_REPLY, 0, 0);
	struct link_message failed = link_reply(LINK_CHANGE_REPLY, 1, 0);
	struct link_message busy = link_reply(LINK_ERROR, TDM_LINK_NOT_READY, 0);
	struct link_message unsupported = link_reply(LINK_ERROR, TDM_LINK_NOT_SUPPORTED, 0);
	struct link_message other = link_reply(6, 0, 0); /* PROPERTIES_CHANGED_RESPONSE */
	struct link_message narrow = single;
	u32 word;

	/* Not ready, a lost reply and the core's own reply are asked again, with a new number. */
	CHECK(BOND(0, { 0, &single }, { 0, &busy }, { -ETIMEDOUT, NULL }, { 0, &other },
		   { 0, &taken }, { 0, &dual }) == 0);
	CHECK(requests == 6 && sleeps == 3 && widened == 1);
	memcpy(&word, log_sent[4] + 8, sizeof(word));
	CHECK(word == (6 | 3U << 27));

	/* A target that stays busy is given up on, and this side still tries. */
	CHECK(BOND(-ETIMEDOUT, { 0, &single }, { 0, &busy }) == -ETIMEDOUT);
	CHECK(requests == 1 + TDM_LINK_TRIES && widened == 1 && narrowed == 1);

	/* One that refuses is not asked twice. */
	CHECK(BOND(0, { 0, &single }, { 0, &unsupported }) == 0);
	CHECK(requests == 2 && !sleeps && widened == 1);
	CHECK(BOND(0, { 0, &single }, { 0, &failed }) == 0);
	CHECK(requests == 2 && widened == 1);
	CHECK(BOND(0, { 0, &unsupported }) == 0);
	CHECK(requests == 1 && widened == 1);
	CHECK(BOND(0, { -EIO, NULL }) == 0);
	CHECK(requests == 1 && widened == 1);

	/* A target with one lane is left alone. */
	narrow.supported_width = 1;
	CHECK(BOND(0, { 0, &narrow }) == -ENODEV);
	CHECK(requests == 1 && !widened && !narrowed);

	/* Lane 1 goes back off when the bond does not complete. */
	CHECK(BOND(-ETIMEDOUT, { 0, &single }, { 0, &taken }, { 0, &dual }) == -ETIMEDOUT);
	CHECK(widened == 1 && narrowed == 1);
}

static struct session shape(u32 frame, u32 block, u32 transfer_kib)
{
	struct session s = { frame, block, min(TDM_DATA_RING_FRAMES, transfer_kib * 1024 / frame) };
	return s;
}

static void test_write_frames(void)
{
	struct session s;

	/* IOMaximumByteCountWrite is 0x100000 (kext 0x2290). */
	CHECK(TDM_DEFAULT_WRITE_KIB == 1024);
	max_write_kib = TDM_DEFAULT_WRITE_KIB;
	s = shape(4096, 512, 8192);
	CHECK(write_frames(&s) == 256);
	s = shape(2048, 512, 8192);
	CHECK(write_frames(&s) == 512);
	s = shape(2048, 4096, 8192);
	CHECK(write_frames(&s) == 512);

	max_write_kib = 4;
	s = shape(4096, 512, 8192);
	CHECK(write_frames(&s) == 1);
	s = shape(2048, 4096, 8192);
	CHECK(write_frames(&s) == 2);
	max_write_kib = 7;
	s = shape(4096, 4096, 8192);
	CHECK(write_frames(&s) == 1);

	max_write_kib = 8192;
	s = shape(4096, 512, 8192);
	CHECK(write_frames(&s) == 2048);
	s = shape(4096, 512, 1024);
	CHECK(write_frames(&s) == 256);
}

/* tdm_request(): the frames and bytes of the command a request sends next. */
static u32 split_piece(const struct session *s, bool write, u32 bytes, u32 limit, u32 *wire)
{
	u32 frames = (bytes + s->frame_size - 1) / s->frame_size;

	*wire = write ? min(frames, limit) : frames;
	return min((u64)bytes, (u64)*wire * s->frame_size);
}

static void test_split(void)
{
	static const u32 frames[] = { 2048, 4096 }, blocks[] = { 512, 4096 };
	static const u32 caps[] = { 4, 5, 7, 8, 64, 1000, 1024, 1025, 4096, 8192 };
	static const u32 transfers[] = { 4, 8, 1024, 8192 };
	unsigned int f, b, c, t, commands = 0;

	for (f = 0; f < 2; f++)
	for (b = 0; b < 2; b++)
	for (c = 0; c < sizeof(caps) / sizeof(*caps); c++)
	for (t = 0; t < sizeof(transfers) / sizeof(*transfers); t++) {
		struct session s = shape(frames[f], blocks[b], transfers[t]);
		u32 unit = max(s.frame_size, s.block_size);
		u32 cap = max(round_down(caps[c] * 1024, unit), unit);
		u32 largest = round_down(s.max_frames * s.frame_size, s.block_size);
		u32 limit, size;

		max_write_kib = caps[c];
		limit = write_frames(&s);
		CHECK(limit >= 1 && limit <= s.max_frames && limit <= TDM_DATA_RING_FRAMES);
		if (!largest)
			continue;
		for (size = s.block_size; size <= largest; size += size < 65536 ? s.block_size :
		     round_down(largest / 7 + s.block_size, s.block_size)) {
			struct request rq = { REQ_OP_WRITE, 8 * 1000, size };
			u64 start = rq.pos;
			u32 left = size, wire, piece, n = 0;
			u8 cdb[16];
			bool ok = true;

			while (left && ok && n++ < 4096) {
				piece = split_piece(&s, true, left, limit, &wire);
				memset(cdb, 0, sizeof(cdb));
				ok = piece && piece <= cap && piece <= left &&
				     piece % s.block_size == 0 && wire <= limit &&
				     wire == (piece + s.frame_size - 1) / s.frame_size &&
				     build_cdb(&s, &rq, piece, cdb) && cdb[0] == 0x2a &&
				     be32(cdb + 2) == rq.pos / (s.block_size >> 9) &&
				     be16(cdb + 7) == piece / s.block_size;
				/* blk_update_request() moves the request on by the piece. */
				rq.pos += piece >> 9;
				rq.bytes -= piece;
				left -= piece;
				commands++;
			}
			CHECK(ok && !left && rq.pos == start + (size >> 9));
			/* A read is never split. */
			CHECK(split_piece(&s, false, size, limit, &wire) == size);
		}
	}
	printf("  %u write commands checked\n", commands);

	/* An 8 MiB write at the defaults is eight commands of 256 frames. */
	{
		struct session s = shape(4096, 512, 8192);
		u32 wire, left = 8 << 20, n = 0;

		max_write_kib = 1024;
		while (left) {
			u32 piece = split_piece(&s, true, left, write_frames(&s), &wire);

			CHECK(piece == 1 << 20 && wire == 256);
			left -= piece;
			n++;
		}
		CHECK(n == 8);
	}
}

static void test_cdb(void)
{
	struct session s = shape(4096, 512, 8192);
	struct request rq = { REQ_OP_READ, 2048, 8 << 20 };
	u8 cdb[16] = { 0 };

	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && cdb[0] == 0x28);
	CHECK(be32(cdb + 2) == 2048 && be16(cdb + 7) == 16384);

	rq = (struct request) { REQ_OP_WRITE, (u64)U32_MAX + 1, 1 << 20 };
	memset(cdb, 0, sizeof(cdb));
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && cdb[0] == 0x8a);
	CHECK(be64(cdb + 2) == (u64)U32_MAX + 1 && be32(cdb + 10) == 2048);
	rq.op = REQ_OP_READ;
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && cdb[0] == 0x88);

	/* The last block a 10-byte command can name. */
	rq = (struct request) { REQ_OP_WRITE, (u64)U32_MAX - 7, 4096 };
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && cdb[0] == 0x2a);
	rq.pos += 1;
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && cdb[0] == 0x8a);

	s = shape(2048, 4096, 8192);
	rq = (struct request) { REQ_OP_WRITE, 80, 8192 };
	memset(cdb, 0, sizeof(cdb));
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb) && be32(cdb + 2) == 10 && be16(cdb + 7) == 2);
	rq.pos = 81;
	CHECK(!build_cdb(&s, &rq, rq.bytes, cdb));
	rq.pos = 80;
	CHECK(!build_cdb(&s, &rq, 2048, cdb));
	CHECK(!build_cdb(&s, &rq, 0, cdb));

	s = shape(4096, 512, 1024);
	rq = (struct request) { REQ_OP_READ, 0, (1 << 20) + 512 };
	CHECK(!build_cdb(&s, &rq, rq.bytes, cdb));

	rq = (struct request) { REQ_OP_FLUSH, 0, 0 };
	memset(cdb, 0, sizeof(cdb));
	CHECK(build_cdb(&s, &rq, 0, cdb) && cdb[0] == 0x35);
	rq.op = REQ_OP_DISCARD;
	CHECK(!build_cdb(&s, &rq, 4096, cdb));

	/* A disk attached read-only sends no write. */
	rq = (struct request) { REQ_OP_WRITE, 0, 4096 };
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb));
	writable = false;
	CHECK(!build_cdb(&s, &rq, rq.bytes, cdb));
	rq.op = REQ_OP_READ;
	CHECK(build_cdb(&s, &rq, rq.bytes, cdb));
	writable = true;
}

int main(void)
{
	static const struct { const char *name; void (*run)(void); } tests[] = {
		{ "control requests match Apple's packets", test_requests },
		{ "control replies are validated", test_replies },
		{ "bond requests match the kernel's packets", test_bond_packets },
		{ "bond answers are handled", test_bond_answers },
		{ "write commands are capped", test_write_frames },
		{ "split writes cover the request in whole blocks", test_split },
		{ "CDBs name the piece sent", test_cdb },
	};
	unsigned int i;

	for (i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		int before = failures;

		tests[i].run();
		printf("%s - %s\n", failures == before ? "ok" : "not ok", tests[i].name);
	}
	printf("%d checks, %d failed\n", checks, failures);
	return failures != 0;
}
