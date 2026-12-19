/*
 * sbstress.c - TC18: stress test nhiều luồng, dữ liệu tự kiểm chứng.
 *
 *   ./sbstress [-d /dev/sbpipe0] [-w 4] [-r 4] [-t 60] [-s 48]
 *
 * W luồng ghi, R luồng đọc, mỗi luồng tự open() thiết bị. Mỗi luồng ghi gửi các
 * bản ghi S byte (S <= 64, nên mỗi write() phải nguyên tử):
 *
 *   off 0  u32 magic      0x53425031 ("SBP1")
 *   off 4  u16 writer id
 *   off 6  u16 size (= S)
 *   off 8  u64 seq        0, 1, 2, ... riêng cho từng writer
 *   off 16 payload        byte i = (seq*31 + id*17 + i) & 0xff
 *   off S-4 u32 checksum  FNV-1a của byte 0..S-5
 *
 * Mọi write() đều đúng S byte và nguyên tử nên số byte trong buffer luôn là bội
 * của S; luồng đọc đọc k*S byte (k ngẫu nhiên 1..4) nên luôn nhận bản ghi trọn
 * vẹn. Phát hiện:
 *   - bị trộn lẫn / hỏng : sai magic, size, checksum hoặc payload
 *   - bị đọc hai lần     : bit (writer, seq) trong bitmap đã được bật
 *   - bị mất             : cuối cùng còn bit (writer, seq < số đã ghi) chưa bật
 *   - sai thứ tự FIFO    : một luồng đọc thấy seq của cùng writer không tăng dần
 *   - ghi/đọc bị cắt     : write() trả khác S, read() trả không phải bội của S
 *   - treo               : 10 s không đọc thêm byte nào, hoặc luồng không kết thúc
 * Phát hiện lỗi thì dừng sớm và in vài lỗi đầu tiên. Mã thoát 0 khi không có lỗi.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAGIC		0x53425031u
#define MAXW		16
#define MAXR		16
#define MAXSEQ		(1ULL << 27)	/* tối đa 134M bản ghi mỗi writer */

static const char *dev = "/dev/sbpipe0";
static int nw = 4, nr = 4, secs = 60, S = 48;

static atomic_int stop;
static uint64_t written[MAXW];		/* số bản ghi writer i đã ghi thành công */
static uint64_t *bitmap[MAXW];
static uint64_t maxseen[MAXW];		/* seq lớn nhất reader thấy: giới hạn vùng quét bitmap */

static atomic_ullong n_read, n_bytes_read;
static atomic_ullong per_reader[MAXR];	/* số byte mỗi luồng đọc đã nhận */
static atomic_ullong e_short_write, e_write_err, e_bad_len, e_corrupt;
static atomic_ullong e_dup, e_order, e_read_err;
static atomic_int live;			/* số luồng chưa kết thúc */
static atomic_int n_detail;		/* số lỗi đã in chi tiết */

/* In chi tiết vài lỗi đầu tiên để lần ra nguyên nhân. */
static void detail(const char *fmt, ...)
{
	char b[200];
	va_list ap;

	if (atomic_fetch_add(&n_detail, 1) >= 5)
		return;
	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	printf("  LỖI: %s\n", b);
}

static unsigned long long errors_now(void)
{
	return atomic_load(&e_dup) + atomic_load(&e_corrupt) +
	       atomic_load(&e_order) + atomic_load(&e_short_write) +
	       atomic_load(&e_write_err) + atomic_load(&e_bad_len) +
	       atomic_load(&e_read_err);
}

static void print_counters(void)
{
	printf("  duplicated=%llu corrupted=%llu out_of_order=%llu short_write=%llu "
	       "write_err=%llu bad_read_len=%llu read_err=%llu\n",
	       (unsigned long long)atomic_load(&e_dup),
	       (unsigned long long)atomic_load(&e_corrupt),
	       (unsigned long long)atomic_load(&e_order),
	       (unsigned long long)atomic_load(&e_short_write),
	       (unsigned long long)atomic_load(&e_write_err),
	       (unsigned long long)atomic_load(&e_bad_len),
	       (unsigned long long)atomic_load(&e_read_err));
}

struct rarg { int id; int fd; };
struct warg { int id; int fd; };

static uint32_t fnv1a(const unsigned char *p, size_t n)
{
	uint32_t h = 2166136261u;

	for (size_t i = 0; i < n; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

static void build(unsigned char *r, uint16_t id, uint64_t seq)
{
	uint32_t m = MAGIC, c;
	uint16_t sz = (uint16_t)S;

	memcpy(r, &m, 4);
	memcpy(r + 4, &id, 2);
	memcpy(r + 6, &sz, 2);
	memcpy(r + 8, &seq, 8);
	for (int i = 16; i < S - 4; i++)
		r[i] = (unsigned char)(seq * 31 + id * 17 + i);
	c = fnv1a(r, S - 4);
	memcpy(r + S - 4, &c, 4);
}

static void *writer(void *a)
{
	struct warg *wa = a;
	unsigned char rec[64];
	uint64_t seq = 0;

	while (!atomic_load(&stop) && seq < MAXSEQ) {
		ssize_t r;

		build(rec, (uint16_t)wa->id, seq);
		r = write(wa->fd, rec, S);
		if (r == S) {
			seq++;
			continue;
		}
		if (r < 0 && errno == EINTR)
			continue;
		if (r >= 0)
			atomic_fetch_add(&e_short_write, 1);
		else
			atomic_fetch_add(&e_write_err, 1);
		detail("writer %d: write(%d) trả %zd (seq %llu)", wa->id, S, r,
		       (unsigned long long)seq);
		break;
	}
	written[wa->id] = seq;
	close(wa->fd);		/* writer cuối đóng -> reader nhận EOF */
	atomic_fetch_sub(&live, 1);
	return NULL;
}

static void check_rec(int rid, const unsigned char *r, uint64_t *last)
{
	uint32_t m, c;
	uint16_t id, sz;
	uint64_t seq, bit, old;

	memcpy(&m, r, 4);
	memcpy(&id, r + 4, 2);
	memcpy(&sz, r + 6, 2);
	memcpy(&seq, r + 8, 8);
	memcpy(&c, r + S - 4, 4);
	if (m != MAGIC || sz != S || id >= nw || seq >= MAXSEQ ||
	    c != fnv1a(r, S - 4)) {
		atomic_fetch_add(&e_corrupt, 1);
		detail("reader %d: bản ghi hỏng/trộn lẫn (magic=%08x writer=%u size=%u seq=%llu)",
		       rid, m, id, sz, (unsigned long long)seq);
		return;
	}
	for (int i = 16; i < S - 4; i++)
		if (r[i] != (unsigned char)(seq * 31 + id * 17 + i)) {
			atomic_fetch_add(&e_corrupt, 1);
			detail("reader %d: payload sai (writer=%u seq=%llu byte %d)",
			       rid, id, (unsigned long long)seq, i);
			return;
		}
	/* FIFO: cùng một luồng đọc phải thấy seq của mỗi writer tăng dần. */
	if (last[id] != UINT64_MAX && seq <= last[id])
		atomic_fetch_add(&e_order, 1);
	last[id] = seq;
	bit = 1ULL << (seq & 63);
	old = __atomic_fetch_or(&bitmap[id][seq >> 6], bit, __ATOMIC_RELAXED);
	for (uint64_t cur = __atomic_load_n(&maxseen[id], __ATOMIC_RELAXED); seq > cur &&
	     !__atomic_compare_exchange_n(&maxseen[id], &cur, seq, 1, __ATOMIC_RELAXED,
					  __ATOMIC_RELAXED);)
		;
	if (old & bit) {
		atomic_fetch_add(&e_dup, 1);
		detail("reader %d: đọc lại lần hai writer=%u seq=%llu", rid, id,
		       (unsigned long long)seq);
	}
	atomic_fetch_add(&n_read, 1);
}

static void *reader(void *a)
{
	struct rarg *ra = a;
	unsigned char buf[4 * 64];
	uint64_t last[MAXW];
	unsigned int seed = 777 + ra->id;

	for (int i = 0; i < MAXW; i++)
		last[i] = UINT64_MAX;
	for (;;) {
		int k = 1 + rand_r(&seed) % 4;
		ssize_t r = read(ra->fd, buf, (size_t)k * S);

		if (r == 0)
			break;			/* EOF: không còn writer, buffer rỗng */
		if (r < 0) {
			if (errno == EINTR)
				continue;
			atomic_fetch_add(&e_read_err, 1);
			break;
		}
		atomic_fetch_add(&n_bytes_read, r);
		atomic_fetch_add(&per_reader[ra->id], r);
		if (r % S) {
			atomic_fetch_add(&e_bad_len, 1);
			detail("reader %d: read trả %zd byte, không phải bội của %d",
			       ra->id, r, S);
			continue;
		}
		for (ssize_t off = 0; off < r; off += S)
			check_rec(ra->id, buf + off, last);
	}
	close(ra->fd);
	atomic_fetch_sub(&live, 1);
	return NULL;
}

/* Driver treo: các luồng không join được, nên báo cáo rồi kết thúc tiến trình. */
static void hang(const char *why)
{
	printf("sbstress: FAIL - TREO: %s; còn %d luồng kẹt, đã đọc %llu bản ghi\n", why,
	       atomic_load(&live), (unsigned long long)atomic_load(&n_read));
	print_counters();
	_exit(3);
}

int main(int argc, char **argv)
{
	pthread_t wt[MAXW], rt[MAXR];
	struct warg wa[MAXW];
	struct rarg ra[MAXR];
	uint64_t total_w = 0, lost = 0, phantom = 0;
	unsigned long long errs, prev = 0;
	int stall = 0;
	int c;

	setvbuf(stdout, NULL, _IOLBF, 0);
	while ((c = getopt(argc, argv, "d:w:r:t:s:")) != -1) {
		switch (c) {
		case 'd': dev = optarg; break;
		case 'w': nw = atoi(optarg); break;
		case 'r': nr = atoi(optarg); break;
		case 't': secs = atoi(optarg); break;
		case 's': S = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-d dev] [-w W] [-r R] [-t secs] [-s size]\n", argv[0]);
			return 2;
		}
	}
	if (nw < 1 || nw > MAXW || nr < 1 || nr > MAXR || S < 24 || S > 64 || secs < 1) {
		fprintf(stderr, "tham số không hợp lệ (1<=w,r<=16, 24<=s<=64)\n");
		return 2;
	}
	for (int i = 0; i < nw; i++) {
		bitmap[i] = calloc(MAXSEQ / 64, sizeof(uint64_t));
		if (!bitmap[i]) {
			perror("calloc");
			return 2;
		}
	}
	printf("sbstress: dev=%s writers=%d readers=%d duration=%ds record=%dB\n",
	       dev, nw, nr, secs, S);

	/* Mở mọi fd trước khi chạy luồng nào, để reader không gặp EOF sớm. */
	for (int i = 0; i < nr; i++) {
		ra[i].id = i;
		ra[i].fd = open(dev, O_RDONLY);
		if (ra[i].fd < 0) {
			perror("open reader");
			return 2;
		}
	}
	for (int i = 0; i < nw; i++) {
		wa[i].id = i;
		wa[i].fd = open(dev, O_WRONLY);
		if (wa[i].fd < 0) {
			perror("open writer");
			return 2;
		}
	}
	atomic_store(&live, nr + nw);
	for (int i = 0; i < nr; i++)
		if ((c = pthread_create(&rt[i], NULL, reader, &ra[i])) != 0) {
			fprintf(stderr, "pthread_create reader: %s\n", strerror(c));
			_exit(2);
		}
	for (int i = 0; i < nw; i++)
		if ((c = pthread_create(&wt[i], NULL, writer, &wa[i])) != 0) {
			fprintf(stderr, "pthread_create writer: %s\n", strerror(c));
			_exit(2);
		}

	for (int t = 1; t <= secs; t++) {
		unsigned long long cur;

		sleep(1);
		cur = atomic_load(&n_bytes_read);
		stall = (cur == prev) ? stall + 1 : 0;
		prev = cur;
		if (errors_now()) {
			/* Không join: với driver hỏng các luồng có thể không kết thúc. */
			printf("sbstress: FAIL - phát hiện lỗi ở giây %d, dừng sớm (đã đọc %llu bản ghi)\n",
			       t, (unsigned long long)atomic_load(&n_read));
			print_counters();
			_exit(1);
		}
		if (stall >= 10)
			hang("10 s không đọc thêm được byte nào");
		if (t % 10 == 0 || t == secs)
			printf("  t=%3ds  records read=%llu\n", t,
			       (unsigned long long)atomic_load(&n_read));
	}
	atomic_store(&stop, 1);
	for (int i = 0; i < 100 && atomic_load(&live) > 0; i++)
		usleep(100000);
	if (atomic_load(&live) > 0)
		hang("luồng không kết thúc sau 10 s");
	for (int i = 0; i < nw + nr; i++) {
		c = pthread_join(i < nw ? wt[i] : rt[i - nw], NULL);
		if (c) {
			fprintf(stderr, "pthread_join: %s\n", strerror(c));
			return 2;
		}
	}

	for (int i = 0; i < nw; i++) {
		/* Chỉ cần quét tới seq lớn nhất đã ghi hoặc đã đọc: phía sau toàn bit 0. */
		uint64_t top = written[i] > maxseen[i] ? written[i] : maxseen[i] + 1;
		uint64_t miss, extra, in = 0, all = 0, nwords = top / 64 + 1;

		if (nwords > MAXSEQ / 64)
			nwords = MAXSEQ / 64;

		total_w += written[i];
		/* in  = số seq < written đã được đọc; all = tổng số bit đã bật. */
		for (uint64_t k = 0; k < nwords; k++) {
			uint64_t v = bitmap[i][k], lo = k * 64;

			if (!v)
				continue;
			all += __builtin_popcountll(v);
			if (lo + 64 <= written[i])
				in += __builtin_popcountll(v);
			else if (lo < written[i])
				in += __builtin_popcountll(v & ((1ULL << (written[i] - lo)) - 1));
		}
		miss = written[i] - in;		/* đã ghi mà không ai đọc được */
		extra = all - in;		/* đọc được seq chưa từng được ghi */
		printf("  writer %d: wrote %llu records, lost %llu, phantom %llu\n", i,
		       (unsigned long long)written[i], (unsigned long long)miss,
		       (unsigned long long)extra);
		lost += miss;
		phantom += extra;
	}

	printf("RESULT-STRESS written=%llu read=%llu bytes_read=%llu\n",
	       (unsigned long long)total_w, (unsigned long long)atomic_load(&n_read),
	       (unsigned long long)atomic_load(&n_bytes_read));
	printf("  lost=%llu phantom=%llu\n", (unsigned long long)lost,
	       (unsigned long long)phantom);
	print_counters();

	/* Mọi luồng đọc phải thực sự tham gia: nếu một reader không bao giờ đọc được gì
	 * thì bài test không còn là "4 reader đồng thời". */
	printf("  bản ghi mỗi reader:");
	for (int i = 0; i < nr; i++)
		printf(" %llu", (unsigned long long)(atomic_load(&per_reader[i]) / S));
	printf("\n");
	errs = lost + phantom + errors_now();
	for (int i = 0; i < nw; i++)
		if (!written[i]) {
			printf("  LỖI: writer %d không ghi được bản ghi nào\n", i);
			errs++;
		}
	for (int i = 0; i < nr; i++)
		if (atomic_load(&per_reader[i]) == 0) {
			printf("  LỖI: reader %d không đọc được bản ghi nào\n", i);
			errs++;
		}
	if (total_w != atomic_load(&n_read))
		errs++;
	if (errs || total_w == 0) {
		printf("sbstress: FAIL (%llu lỗi)\n", errs);
		return 1;
	}
	printf("sbstress: PASS - mỗi bản ghi được đọc đúng một lần, không hỏng; mỗi reader "
	       "thấy seq của từng writer tăng dần; mọi reader đều đọc được dữ liệu\n");
	return 0;
}
