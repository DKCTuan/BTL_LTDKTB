/*
 * sbtest.c - các test chức năng cho /dev/sbpipe0, /dev/sbpipe1.
 *
 *   ./sbtest TC02 TC03 ...    chạy các test được chỉ định
 *   ./sbtest all              chạy mọi test trong file này
 *   ./sbtest list             liệt kê test
 *
 * Mỗi test chạy trong một tiến trình con riêng (nhóm tiến trình riêng). Hết thời
 * gian cho phép mà chưa xong thì cả nhóm bị SIGKILL và test bị tính là FAIL
 * (driver treo / deadlock). Mã thoát: 0 nếu mọi test đạt, 1 nếu có test hỏng.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *DEV[2] = { "/dev/sbpipe0", "/dev/sbpipe1" };
static size_t cap = 4096;

/* Thời hạn cho một thao tác lẽ ra phải hoàn tất (thức dậy, trả về). Đủ rộng cho máy
 * chậm như QEMU giả lập ARM64 với kernel debug; driver treo vẫn bị phát hiện. */
#define WAKE_MS 5000

/* volatile để trình biên dịch không phát hiện (và cảnh báo) con trỏ cố ý sai. */
static void *volatile BADPTR = (void *)1;
static void *volatile NULLPTR;

/* ------------------------------------------------------------------ helpers */

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

#define FAIL(...) do { \
	printf("    FAIL (line %d): ", __LINE__); printf(__VA_ARGS__); printf("\n"); \
	return 1; } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)
#define OK(...) do { printf("    ok: "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int dopen(int idx, int flags)
{
	int fd = open(DEV[idx], flags);

	if (fd < 0)
		printf("    open(%s): %s\n", DEV[idx], strerror(errno));
	return fd;
}

/* Lấy hết dữ liệu còn lại trong thiết bị để test bắt đầu từ buffer rỗng. */
static void drain(int idx)
{
	char b[4096];
	int fd = open(DEV[idx], O_RDONLY | O_NONBLOCK);

	if (fd < 0)
		return;
	while (read(fd, b, sizeof(b)) > 0)
		;
	close(fd);
}

static unsigned char pat(size_t i)
{
	return (unsigned char)((i * 7 + 13) % 251);
}

/* Ghi đủ n byte mẫu pat(off..off+n) (gọi write nhiều lần nếu cần). */
static ssize_t write_pat(int fd, size_t off, size_t n)
{
	unsigned char b[4096];
	size_t done = 0;

	while (done < n) {
		size_t k = n - done < sizeof(b) ? n - done : sizeof(b);
		ssize_t r;

		for (size_t i = 0; i < k; i++)
			b[i] = pat(off + done + i);
		r = write(fd, b, k);
		if (r <= 0)
			return done ? (ssize_t)done : r;
		done += r;
	}
	return done;
}

/* Đọc cho đến khi đủ n byte hoặc read trả <= 0. */
static ssize_t read_full(int fd, void *buf, size_t n)
{
	size_t done = 0;

	while (done < n) {
		ssize_t r = read(fd, (char *)buf + done, n - done);

		if (r <= 0)
			return done ? (ssize_t)done : r;
		done += r;
	}
	return done;
}

static char proc_state(pid_t pid)
{
	char path[64], b[512], *q;
	FILE *f;
	size_t n;

	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return '?';
	n = fread(b, 1, sizeof(b) - 1, f);
	fclose(f);
	b[n] = 0;
	q = strrchr(b, ')');
	return (q && q[1] && q[2]) ? q[2] : '?';
}

/*
 * Tiến trình đang ở trong read/write/poll? Đọc số syscall từ /proc/<pid>/syscall
 * Thiếu bằng chứng syscall thì không công nhận phép thử blocking.
 */
static int in_io_syscall(pid_t pid)
{
	char path[64];
	long nr;
	FILE *f;
	int ok;

	snprintf(path, sizeof(path), "/proc/%d/syscall", (int)pid);
	f = fopen(path, "r");
	if (!f) {
		printf("    FAIL: không đọc được %s: %s\n", path, strerror(errno));
		exit(1);
	}
	ok = fscanf(f, "%ld", &nr) == 1;
	fclose(f);
	if (!ok)
		return 0;
	return nr == SYS_read || nr == SYS_write || nr == SYS_ppoll
#ifdef SYS_poll
	       || nr == SYS_poll
#endif
	       ;
}

/*
 * Tiến trình con đang ngủ bên trong lời gọi read/write/poll? Chờ tối đa 10 s cho nó
 * vào tới lời gọi đó (trên máy chậm, fork và chuẩn bị có thể mất hàng trăm ms), rồi
 * xác nhận sau 300 ms nó vẫn ngủ ở đó. Trả 0 nếu con đã kết thúc, tức là lời gọi
 * không chặn.
 */
static int is_blocked(pid_t pid)
{
	long end = now_ms() + 10000;
	int st;

	while (now_ms() < end) {
		if (waitpid(pid, &st, WNOHANG) != 0)
			return 0;
		if (proc_state(pid) == 'S' && in_io_syscall(pid)) {
			msleep(300);
			if (waitpid(pid, &st, WNOHANG) != 0)
				return 0;
			if (proc_state(pid) == 'S' && in_io_syscall(pid))
				return 1;
		}
		msleep(20);
	}
	return 0;
}

static int wait_timeout(pid_t pid, int ms, int *status)
{
	long end = now_ms() + ms;

	for (;;) {
		pid_t r = waitpid(pid, status, WNOHANG);

		if (r == pid)
			return 0;
		if (r < 0 || now_ms() > end)
			return -1;
		msleep(5);
	}
}

/* --------------------------------------------- thao tác bất đồng bộ (fork) */

enum { OP_READ, OP_WRITE, OP_POLL };
enum { SIG_NONE, SIG_NORESTART, SIG_RESTART };

struct opres {
	ssize_t ret;
	int err;
	short revents;
	long elapsed_ms;
	unsigned char data[512];
};

static void on_sig(int s) { (void)s; }

/*
 * Fork một tiến trình con chỉ giữ lại fd (đóng mọi fd khác, để không giữ hộ
 * phiên mở của cha), thực hiện một thao tác rồi gửi kết quả về qua pipe.
 * OP_POLL: chỉ cha đặt timeout. Poll không tự kiểm tra lại khi hết hạn.
 */
static pid_t async_op(int op, int fd, const void *buf, size_t len, int sigmode,
		      int *resfd)
{
	int p[2];
	pid_t pid;

	/* Lỗi hệ thống ở đây làm test (đang chạy trong tiến trình con riêng) FAIL ngay,
	 * tránh truyền pid -1 cho waitpid()/kill(). */
	if (pipe(p)) {
		printf("    FAIL: pipe: %s\n", strerror(errno));
		exit(1);
	}
	pid = fork();
	if (pid < 0) {
		printf("    FAIL: fork: %s\n", strerror(errno));
		exit(1);
	}
	if (pid == 0) {
		struct opres r;
		long t0;

		memset(&r, 0, sizeof(r));
		for (int i = 3; i < 1024; i++)
			if (i != fd && i != p[1])
				close(i);
		if (sigmode != SIG_NONE) {
			struct sigaction sa;

			memset(&sa, 0, sizeof(sa));
			sa.sa_handler = on_sig;
			sigemptyset(&sa.sa_mask);
			sa.sa_flags = (sigmode == SIG_RESTART) ? SA_RESTART : 0;
			if (sigaction(SIGUSR1, &sa, NULL)) {
				perror("sigaction");
				_exit(2);
			}
		}
		t0 = now_ms();
		if (op == OP_WRITE) {
			r.ret = write(fd, buf, len);
		} else if (op == OP_READ) {
			r.ret = read(fd, r.data, len < sizeof(r.data) ? len : sizeof(r.data));
		} else {
			struct pollfd pfd = { .fd = fd, .events = (short)len };

			r.ret = poll(&pfd, 1, -1);
			r.revents = pfd.revents;
		}
		r.err = errno;
		r.elapsed_ms = now_ms() - t0;
		if (write(p[1], &r, sizeof(r)) != sizeof(r))
			_exit(2);
		_exit(0);
	}
	close(p[1]);
	*resfd = p[0];
	return pid;
}

static int get_result(pid_t pid, int resfd, int ms, struct opres *r)
{
	int st;
	ssize_t n;

	if (wait_timeout(pid, ms, &st)) {
		kill(pid, SIGKILL);
		(void)wait_timeout(pid, 1000, &st);
		close(resfd);
		return -1;
	}
	n = read(resfd, r, sizeof(*r));
	close(resfd);
	return WIFEXITED(st) && !WEXITSTATUS(st) && n == (ssize_t)sizeof(*r) ? 0 : -1;
}

/* poll() không chờ. Lỗi syscall hoặc POLLERR/POLLNVAL làm test FAIL ngay, để các
 * kiểm tra bit phía sau không bao giờ đúng nhờ giá trị -1. */
static short poll_now(int fd, short events)
{
	struct pollfd pfd = { .fd = fd, .events = events };

	if (poll(&pfd, 1, 0) < 0 || (pfd.revents & (POLLERR | POLLNVAL))) {
		printf("    FAIL: poll(fd %d): %s, revents=0x%x\n", fd, strerror(errno), pfd.revents);
		exit(1);
	}
	return pfd.revents;
}

/* ------------------------------------------------------------------- tests */

/* TC02: thiết bị là stream, lseek()/pread() trả ESPIPE. */
static int tc02_lseek(void)
{
	char c;
	int fd = dopen(0, O_RDWR);

	CHECK(fd >= 0, "open");
	errno = 0;
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE,
	      "lseek SEEK_SET: errno=%s", strerror(errno));
	errno = 0;
	CHECK(lseek(fd, 10, SEEK_CUR) == -1 && errno == ESPIPE,
	      "lseek SEEK_CUR: errno=%s", strerror(errno));
	errno = 0;
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE,
	      "lseek SEEK_END: errno=%s", strerror(errno));
	OK("lseek(SET/CUR/END) = -1, errno = ESPIPE");
	errno = 0;
	CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE,
	      "pread: errno=%s", strerror(errno));
	OK("pread = -1, errno = ESPIPE");
	return 0;
}

/* TC03: read() khi có dữ liệu: tối đa số byte yêu cầu, FIFO, byte đã đọc bị xóa. */
static int tc03_read_data(void)
{
	static char b[(1 << 20) + 64];	/* đủ cho capacity lớn nhất (1 MiB) */
	struct opres res;
	pid_t pid;
	int rf;
	ssize_t r;
	int w, rd;

	drain(0);
	w = dopen(0, O_WRONLY);
	rd = dopen(0, O_RDONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	CHECK(write(w, "ABCDEFGHIJ", 10) == 10, "write 10");
	r = read(rd, b, 3);
	CHECK(r == 3 && !memcmp(b, "ABC", 3), "read(3) = %zd '%.*s'", r, (int)(r > 0 ? r : 0), b);
	OK("read(3) -> 3 byte 'ABC' (byte cũ nhất trước)");
	r = read(rd, b, 100);
	CHECK(r == 7 && !memcmp(b, "DEFGHIJ", 7), "read(100) = %zd", r);
	OK("read(100) -> 7 byte 'DEFGHIJ' (chỉ trả số byte đang có)");

	fcntl(rd, F_SETFL, O_NONBLOCK);
	errno = 0;
	r = read(rd, b, 10);
	CHECK(r == -1 && errno == EAGAIN, "buffer phải rỗng sau khi đọc hết: r=%zd", r);
	OK("đọc lại -> EAGAIN: byte đã đọc đã bị xóa khỏi buffer");
	fcntl(rd, F_SETFL, 0);

	/* Vòng tròn: head đang ở 10; ghi/đọc cap-15 để head về cap-5, rồi ghi 20 byte
	 * vượt qua cuối mảng. */
	CHECK(write_pat(w, 0, cap - 15) == (ssize_t)(cap - 15), "write cap-15");
	CHECK(read_full(rd, b, cap - 15) == (ssize_t)(cap - 15), "read cap-15");
	for (size_t i = 0; i < cap - 15; i++)
		CHECK((unsigned char)b[i] == pat(i), "sai byte %zu", i);
	CHECK(write_pat(w, 1000, 20) == 20, "write 20 (wrap)");
	CHECK(read_full(rd, b, 20) == 20, "read 20 (wrap)");
	for (size_t i = 0; i < 20; i++)
		CHECK((unsigned char)b[i] == pat(1000 + i), "wrap: sai byte %zu", i);
	OK("dữ liệu đúng thứ tự khi vòng qua cuối ring buffer");

	/* read/write 0 byte: trả 0 ngay, không ngủ, không đổi buffer (rỗng và đầy). */
	pid = async_op(OP_READ, rd, NULL, 0, SIG_NONE, &rf);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0 && res.ret == 0,
	      "read(0) khi rỗng phải trả 0 ngay");
	CHECK(write_pat(w, 0, cap) == (ssize_t)cap, "fill");
	pid = async_op(OP_WRITE, w, "x", 0, SIG_NONE, &rf);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0 && res.ret == 0,
	      "write(0) khi đầy phải trả 0 ngay");
	CHECK(read_full(rd, b, cap) == (ssize_t)cap, "read lại đủ cap byte");
	for (size_t i = 0; i < cap; i++)
		CHECK((unsigned char)b[i] == pat(i), "byte %zu đổi sau read/write 0 byte", i);
	OK("read(0) khi rỗng và write(0) khi đầy trả 0 ngay, buffer không đổi");
	return 0;
}

/* TC04: read() khi rỗng và còn writer: ngủ cho đến khi có dữ liệu. */
static int tc04_read_block(void)
{
	struct opres res;
	int w, rd, rf;
	pid_t pid;

	drain(0);
	w = dopen(0, O_WRONLY);
	rd = dopen(0, O_RDONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	pid = async_op(OP_READ, rd, NULL, 100, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "reader không ngủ khi buffer rỗng (state=%c)", proc_state(pid));
	OK("reader đang ngủ (state S) khi buffer rỗng và writer còn mở");
	CHECK(write(w, "Z", 1) == 1, "write");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "reader không được đánh thức trong %d s", WAKE_MS / 1000);
	CHECK(res.ret == 1 && res.data[0] == 'Z', "reader nhận ret=%zd", res.ret);
	OK("sau write('Z'), reader thức dậy và nhận đúng 1 byte 'Z'");
	return 0;
}

/* TC05: read() khi rỗng và không còn writer: trả 0. */
static int tc05_read_eof(void)
{
	struct opres res;
	char b[16];
	int w, rd, rf;
	long t0;
	ssize_t r;
	pid_t pid;

	drain(0);
	/* (a) Không có writer nào. */
	rd = dopen(0, O_RDONLY);
	CHECK(rd >= 0, "open");
	t0 = now_ms();
	r = read(rd, b, sizeof(b));
	CHECK(r == 0 && now_ms() - t0 < 2000, "read = %zd sau %ld ms", r, now_ms() - t0);
	OK("(a) rỗng, không có writer -> read trả 0 ngay");

	/* (b) Reader đang ngủ, writer cuối cùng đóng -> reader nhận 0. */
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0, "open w");
	pid = async_op(OP_READ, rd, NULL, 16, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "reader phải ngủ khi còn writer");
	close(w);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "reader không thức khi writer cuối đóng");
	CHECK(res.ret == 0, "reader nhận %zd, mong đợi 0", res.ret);
	OK("(b) reader đang ngủ nhận 0 (EOF) khi writer cuối cùng đóng");

	/* (c) Dữ liệu còn lại vẫn đọc được sau khi writer đóng, rồi mới tới EOF. */
	w = dopen(0, O_WRONLY);
	CHECK(write(w, "hello", 5) == 5, "write");
	close(w);
	r = read(rd, b, sizeof(b));
	CHECK(r == 5 && !memcmp(b, "hello", 5), "read = %zd", r);
	r = read(rd, b, sizeof(b));
	CHECK(r == 0, "read sau khi hết dữ liệu = %zd", r);
	OK("(c) đọc hết 'hello' còn lại, lần sau trả 0");

	/* (d) Nhiều writer, có fd dup(): EOF chỉ khi struct file ghi cuối cùng được thả. */
	{
		int w2, wd;

		w = dopen(0, O_WRONLY);
		w2 = dopen(0, O_WRONLY);
		CHECK(w >= 0 && w2 >= 0, "open 2 writer");
		wd = dup(w);
		CHECK(wd >= 0, "dup");
		pid = async_op(OP_READ, rd, NULL, 16, SIG_NONE, &rf);
		CHECK(is_blocked(pid), "reader phải ngủ khi còn writer");
		close(w);
		CHECK(is_blocked(pid), "reader thức dù fd dup của writer còn mở");
		close(w2);
		CHECK(is_blocked(pid), "reader thức dù fd dup của writer còn mở");
		close(wd);
		CHECK(get_result(pid, rf, WAKE_MS, &res) == 0 && res.ret == 0,
		      "reader không nhận EOF khi writer cuối cùng đóng");
	}
	OK("(d) 2 writer + 1 fd dup: reader chỉ nhận 0 sau khi đóng fd ghi cuối cùng");
	return 0;
}

/* TC06: write() khi còn chỗ: lưu nhiều nhất có thể, trả số byte đã lưu. */
static int tc06_write_space(void)
{
	static unsigned char b[1 << 21];
	int w, rd;
	ssize_t r;

	drain(0);
	rd = dopen(0, O_RDONLY | O_NONBLOCK);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	r = write_pat(w, 0, cap - 10);
	CHECK(r == (ssize_t)(cap - 10), "write cap-10 = %zd", r);
	for (int i = 0; i < 100; i++)
		b[i] = pat(cap - 10 + i);
	r = write(w, b, 100);
	CHECK(r == 10, "write(100) khi còn 10 byte trống trả %zd, mong đợi 10", r);
	OK("write(100) khi còn 10 byte trống -> trả 10");

	r = read_full(rd, b, sizeof(b));
	CHECK(r == (ssize_t)cap, "đọc lại được %zd byte, mong đợi %zu", r, cap);
	for (size_t i = 0; i < cap; i++)
		CHECK(b[i] == pat(i), "byte %zu sai", i);
	OK("đọc lại đúng %zu byte theo thứ tự", cap);
	return 0;
}

/* TC07: write() khi đầy: ngủ cho đến khi reader giải phóng chỗ. */
static int tc07_write_block(void)
{
	struct opres res;
	char b[4];
	int w, rd, rf;
	pid_t pid;

	drain(0);
	rd = dopen(0, O_RDONLY);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");
	CHECK(write_pat(w, 0, cap) == (ssize_t)cap, "fill");

	pid = async_op(OP_WRITE, w, "Q", 1, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "writer không ngủ khi buffer đầy");
	OK("writer ngủ khi buffer đầy");
	CHECK(read(rd, b, 1) == 1, "read 1");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0,
	      "writer không thức sau khi reader giải phóng chỗ (deadlock?)");
	CHECK(res.ret == 1, "writer trả %zd", res.ret);
	OK("reader đọc 1 byte -> writer thức dậy, ghi được 1 byte");
	return 0;
}

/* TC08: write() <= 64 byte được lưu một lần, không bị cắt; > 64 thì được phép cắt. */
static int tc08_write_atomic(void)
{
	static unsigned char b[1 << 21];
	unsigned char rec[65];
	struct opres res;
	int w, rd, rf;
	ssize_t r;
	pid_t pid;

	memset(rec, '#', sizeof(rec));
	drain(0);
	rd = dopen(0, O_RDONLY);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	/* Đúng với mọi capacity >= 64: còn trống 30 byte, cần giải phóng thêm 34. */
	CHECK(write_pat(w, 0, cap - 30) == (ssize_t)(cap - 30), "fill cap-30");
	pid = async_op(OP_WRITE, w, rec, 64, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "write(64) khi chỉ còn 30 byte trống phải chờ, không được ghi một phần");
	/* POLLOUT chỉ chứng minh còn chỗ. Thử ghi trọn 30 byte bằng fd khác
	 * để phát hiện cả trường hợp writer lén ghi trước 1..29 byte. */
	CHECK(poll_now(rd, POLLOUT) & POLLOUT, "mất POLLOUT khi còn chỗ");
	int probe = dopen(0, O_WRONLY | O_NONBLOCK);
	CHECK(probe >= 0 && write_pat(probe, cap - 30, 30) == 30, "không còn đủ 30 byte trống");
	close(probe);
	CHECK(!(poll_now(rd, POLLOUT) & POLLOUT), "đã đầy mà vẫn báo POLLOUT");
	CHECK(read_full(rd, b, 30) == 30, "read 30");
	CHECK(is_blocked(pid), "writer 64 thức khi mới có 30 byte trống");
	OK("writer 64 vẫn ngủ, writer nonblock ghi đủ 30 byte trống");
	CHECK(read_full(rd, b, 34) == 34, "read 34");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "writer không thức");
	CHECK(res.ret == 64, "write(64) trả %zd", res.ret);
	OK("sau khi giải phóng 34 byte (đủ 64 trống) -> write(64) trả 64");

	/* Đã đọc 30 + 34 byte mẫu, còn cap-64 byte mẫu rồi 64 byte '#'. */
	r = read_full(rd, b, cap);
	CHECK(r == (ssize_t)cap, "đọc %zd, mong đợi %zu", r, cap);
	for (size_t i = 0; i < cap - 64; i++)
		CHECK(b[i] == pat(64 + i), "byte %zu sai", i);
	for (size_t i = cap - 64; i < cap; i++)
		CHECK(b[i] == '#', "khối 64 byte bị hỏng tại %zu", i - (cap - 64));
	OK("khối 64 byte nằm liền nhau ở cuối buffer");

	/* Ranh giới: 65 byte không bắt buộc nguyên tử -> ghi phần vừa chỗ. */
	CHECK(write_pat(w, 0, cap - 30) == (ssize_t)(cap - 30), "fill cap-30");
	r = write(w, rec, 65);
	CHECK(r == 30, "write(65) khi còn 30 byte trống trả %zd, mong đợi 30", r);
	OK("write(65) khi còn 30 byte trống -> trả 30 (chỉ <= 64 mới nguyên tử)");
	drain(0);
	return 0;
}

/*
 * TC09: nhiều tiến trình ghi khối <= 64 byte đồng thời. Bản ghi dài 6..64 byte:
 *   [len] [ký tự 'A'+id] [seq thấp] [seq cao] [len-4 byte = 'A'+id]
 * Một reader duy nhất đọc theo khối 1000 byte (cắt ngang bản ghi) rồi ghép lại.
 * Byte lạ trong bản ghi = bị trộn; seq của mỗi writer phải là 0, 1, 2, ... liên
 * tiếp = không mất, không lặp, đúng thứ tự FIFO.
 */
#define T09_WRITERS 8
#define T09_RECS    20000
static int tc09_interleave(void)
{
	long next[T09_WRITERS] = { 0 };	/* seq mong đợi tiếp theo của mỗi writer */
	/* Đếm riêng từng loại bất thường (một bản ghi có thể thuộc nhiều loại). */
	long bad_frame = 0;	/* byte đầu bản ghi không phải độ dài hợp lệ: mất khung */
	long bad_id = 0;	/* bản ghi có id writer không hợp lệ */
	long bad_payload = 0;	/* bản ghi lẫn byte của writer khác */
	long bad_seq = 0;	/* bản ghi sai số thứ tự: mất, lặp hoặc đảo thứ tự */
	int ready[2], w0, rd, bad = 0;
	unsigned char b[1000], rec[64];
	size_t have = 0, total = 0, nrec = 0;
	pid_t pids[T09_WRITERS];
	char c;

	drain(0);
	rd = dopen(0, O_RDONLY);
	w0 = dopen(0, O_WRONLY);	/* giữ một writer cho đến khi mọi con đã mở */
	CHECK(rd >= 0 && w0 >= 0, "open");
	CHECK(pipe(ready) == 0, "pipe");

	for (int id = 0; id < T09_WRITERS; id++) {
		pids[id] = fork();
		CHECK(pids[id] >= 0, "fork: %s", strerror(errno));
		if (pids[id] == 0) {
			unsigned int seed = 1234 + id;
			unsigned char r[64];
			int fd;

			close(rd);
			close(w0);
			close(ready[0]);
			fd = open(DEV[0], O_WRONLY);
			if (fd < 0)
				_exit(3);
			if (write(ready[1], "x", 1) != 1)
				_exit(3);
			close(ready[1]);
			for (int k = 0; k < T09_RECS; k++) {
				int len = 6 + rand_r(&seed) % 59;	/* 6..64 */

				memset(r, 'A' + id, len);
				r[0] = (unsigned char)len;
				r[2] = (unsigned char)(k & 0xff);
				r[3] = (unsigned char)(k >> 8);
				if (write(fd, r, len) != len)
					_exit(4);	/* <= 64 byte phải ghi trọn một lần */
			}
			_exit(0);
		}
	}
	close(ready[1]);
	for (int i = 0; i < T09_WRITERS; i++)
		CHECK(read(ready[0], &c, 1) == 1, "writer con không mở được thiết bị");
	close(w0);	/* từ giờ chỉ còn các writer con; khi chúng thoát, reader nhận EOF */

	for (;;) {
		ssize_t r = read(rd, b, sizeof(b));

		if (r < 0)
			FAIL("read: %s", strerror(errno));
		if (r == 0)
			break;
		total += r;
		for (ssize_t i = 0; i < r; i++) {
			rec[have++] = b[i];
			if (rec[0] < 6 || rec[0] > 64) {	/* byte đầu không phải độ dài hợp lệ */
				bad_frame++;
				have = 0;
				continue;
			}
			if (have < rec[0])
				continue;
			{
				int len = rec[0], id = rec[1] - 'A';
				long seq = rec[2] | (rec[3] << 8);

				have = 0;
				if (id < 0 || id >= T09_WRITERS) {
					bad_id++;
					continue;
				}
				for (int k = 4; k < len; k++)
					if (rec[k] != rec[1]) {
						bad_payload++;
						break;
					}
				if (seq != next[id] && bad_seq++ < 5)
					printf("    writer %d: nhận seq %ld, mong đợi %ld (mất/lặp/sai thứ tự)\n",
					       id, seq, next[id]);
				next[id] = seq + 1;
				nrec++;
			}
		}
		bad = bad_frame || bad_id || bad_payload || bad_seq;
		if (bad)	/* dừng ngay: driver hỏng có thể không bao giờ trả EOF */
			FAIL("sau %zu byte đầu (tách được %zu bản ghi): %ld byte mất khung, "
			     "%ld bản ghi sai id, %ld bản ghi lẫn byte lạ, %ld bản ghi sai số thứ tự",
			     total, nrec, bad_frame, bad_id, bad_payload, bad_seq);
	}
	for (int i = 0; i < T09_WRITERS; i++) {
		int st;

		CHECK(waitpid(pids[i], &st, 0) == pids[i], "waitpid writer %d: %s", i, strerror(errno));
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0,
		      "writer %d thoát với mã %d (4 = write <= 64 byte bị cắt)", i,
		      WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	}
	printf("    info: đọc %zu byte, %zu bản ghi, 0 bất thường, %zu byte dư\n", total, nrec, have);
	CHECK(bad == 0 && have == 0, "phát hiện bản ghi bị trộn lẫn / hỏng");
	for (int i = 0; i < T09_WRITERS; i++)
		CHECK(next[i] == T09_RECS, "writer %d: nhận tới seq %ld, mong đợi %d bản ghi",
		      i, next[i], T09_RECS);
	OK("%d tiến trình x %d bản ghi (6..64 byte): không trộn, không mất, không lặp, đúng thứ tự",
	   T09_WRITERS, T09_RECS);
	return 0;
}

/* TC10: O_NONBLOCK, tình huống lẽ ra phải ngủ -> EAGAIN. */
static int tc10_nonblock(void)
{
	char b[64] = { 0 };
	ssize_t r;
	int w, rd;

	drain(0);
	rd = dopen(0, O_RDONLY | O_NONBLOCK);
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	CHECK(w >= 0 && rd >= 0, "open");

	errno = 0;
	r = read(rd, b, 10);
	CHECK(r == -1 && errno == EAGAIN, "read rỗng: r=%zd errno=%s", r, strerror(errno));
	OK("read rỗng (writer còn mở) -> EAGAIN");

	CHECK(write_pat(w, 0, cap) == (ssize_t)cap, "fill");
	errno = 0;
	r = write(w, b, 1);
	CHECK(r == -1 && errno == EAGAIN, "write đầy: r=%zd errno=%s", r, strerror(errno));
	OK("write khi đầy -> EAGAIN");

	CHECK(read(rd, b, 30) == 30, "read 30");
	errno = 0;
	r = write(w, b, 64);
	CHECK(r == -1 && errno == EAGAIN, "write(64) còn 30 trống: r=%zd errno=%s", r, strerror(errno));
	OK("write(64) khi chỉ còn 30 byte trống -> EAGAIN (không ghi một phần)");
	CHECK(write(w, b, 30) == 30, "write 30");
	OK("write(30) khi còn 30 byte trống -> 30");
	drain(0);
	return 0;
}

/* TC11: đang ngủ thì nhận tín hiệu -> -ERESTARTSYS. */
static int tc11_signal(void)
{
	struct opres res;
	int w, rd, rf;
	pid_t pid;

	drain(0);
	rd = dopen(0, O_RDONLY);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	/* Không SA_RESTART: -ERESTARTSYS được kernel đổi thành EINTR. */
	pid = async_op(OP_READ, rd, NULL, 10, SIG_NORESTART, &rf);
	CHECK(is_blocked(pid), "reader không ngủ");
	CHECK(kill(pid, SIGUSR1) == 0, "SIGUSR1: %s", strerror(errno));
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "reader không thức khi nhận tín hiệu");
	CHECK(res.ret == -1 && res.err == EINTR, "read trả %zd errno=%s", res.ret, strerror(res.err));
	OK("read đang ngủ + SIGUSR1 (không SA_RESTART) -> -1/EINTR");

	/* Có SA_RESTART: syscall tự chạy lại -> chứng tỏ driver trả -ERESTARTSYS
	 * (nếu driver trả -EINTR thì sẽ không được chạy lại). */
	pid = async_op(OP_READ, rd, NULL, 10, SIG_RESTART, &rf);
	CHECK(is_blocked(pid), "reader không ngủ");
	CHECK(kill(pid, SIGUSR1) == 0, "SIGUSR1: %s", strerror(errno));
	CHECK(is_blocked(pid), "với SA_RESTART, read phải được khởi động lại và ngủ tiếp");
	CHECK(write(w, "R", 1) == 1, "write");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "reader không thức");
	CHECK(res.ret == 1 && res.data[0] == 'R', "read trả %zd", res.ret);
	OK("read + SIGUSR1 (SA_RESTART) -> syscall chạy lại, nhận 'R': driver trả -ERESTARTSYS");

	CHECK(write_pat(w, 0, cap) == (ssize_t)cap, "fill");
	pid = async_op(OP_WRITE, w, "W", 1, SIG_NORESTART, &rf);
	CHECK(is_blocked(pid), "writer không ngủ");
	CHECK(kill(pid, SIGUSR1) == 0, "SIGUSR1: %s", strerror(errno));
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "writer không thức khi nhận tín hiệu");
	CHECK(res.ret == -1 && res.err == EINTR, "write trả %zd errno=%s", res.ret, strerror(res.err));
	OK("write đang ngủ + SIGUSR1 -> -1/EINTR");

	pid = async_op(OP_WRITE, w, "W", 1, SIG_RESTART, &rf);
	CHECK(is_blocked(pid), "writer không ngủ");
	CHECK(kill(pid, SIGUSR1) == 0, "SIGUSR1: %s", strerror(errno));
	CHECK(is_blocked(pid), "với SA_RESTART, write phải được khởi động lại");
	{
		char c;

		CHECK(read(rd, &c, 1) == 1, "read");
	}
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "writer không thức");
	CHECK(res.ret == 1, "write trả %zd", res.ret);
	OK("write + SIGUSR1 (SA_RESTART) -> syscall chạy lại thành công");
	drain(0);
	return 0;
}

/* TC12: con trỏ user không hợp lệ -> EFAULT, buffer không thay đổi. */
static int tc12_efault(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	char b[256];
	unsigned char *m, *edge;
	ssize_t r;
	int w, rd;

	m = mmap(NULL, 2 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(m != MAP_FAILED, "mmap");
	memset(m, 'x', ps);
	munmap(m + ps, ps);		/* trang thứ hai không còn hợp lệ */

	drain(0);
	rd = dopen(0, O_RDONLY | O_NONBLOCK);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	/*
	 * Lỗi ở lần chép thứ hai khi dữ liệu vắt qua cuối ring. run_tests.sh nạp lại
	 * module trước mỗi test nên ở đây head = 0: ghi/đọc cap-6 byte đưa head tới
	 * cap-6, 20 byte tiếp theo nằm ở 6 byte cuối mảng + 14 byte đầu mảng. Con trỏ
	 * user m+ps-6 chỉ hợp lệ 6 byte, nên đoạn thứ hai (14 byte) bị lỗi. (Nếu module
	 * không vừa nạp lại, vị trí cắt khác đi nhưng các kiểm tra vẫn đúng.)
	 */
	{
		static unsigned char big[(1 << 20) + 64];

		CHECK(write_pat(w, 0, cap - 6) == (ssize_t)(cap - 6), "write cap-6");
		CHECK(read_full(rd, big, cap - 6) == (ssize_t)(cap - 6), "read cap-6");
		CHECK(write_pat(w, 500, 20) == 20, "write 20 (vắt qua cuối ring)");
		errno = 0;
		r = read(rd, m + ps - 6, 20);
		CHECK(r == -1 && errno == EFAULT, "read lỗi ở đoạn thứ hai: r=%zd errno=%s", r, strerror(errno));
		r = read(rd, big, sizeof(big));
		CHECK(r == 20, "sau read lỗi còn %zd byte, mong đợi 20", r);
		for (int i = 0; i < 20; i++)
			CHECK(big[i] == pat(500 + i), "byte %d sai sau read lỗi", i);
		OK("read lỗi ở đoạn chép thứ hai (vắt qua cuối ring) -> EFAULT, 20 byte còn nguyên");

		/* head = 14: ghi/đọc cap-20 byte để vị trí ghi (tail) về cap-6, buffer rỗng. */
		CHECK(write_pat(w, 0, cap - 20) == (ssize_t)(cap - 20), "write cap-20");
		CHECK(read_full(rd, big, cap - 20) == (ssize_t)(cap - 20), "read cap-20");
		errno = 0;
		r = write(w, m + ps - 6, 20);	/* 6 byte cuối mảng chép được, 14 byte sau lỗi */
		CHECK(r == -1 && errno == EFAULT, "write lỗi ở đoạn thứ hai: r=%zd errno=%s", r, strerror(errno));
		errno = 0;
		CHECK(read(rd, big, 1) == -1 && errno == EAGAIN, "write lỗi đã để lại byte trong buffer");
		CHECK(write_pat(w, 700, 20) == 20, "write 20");
		r = read(rd, big, sizeof(big));
		CHECK(r == 20, "đọc được %zd byte", r);
		for (int i = 0; i < 20; i++)
			CHECK(big[i] == pat(700 + i), "byte %d sai", i);
		OK("write lỗi ở đoạn chép thứ hai -> EFAULT, buffer vẫn rỗng; ghi/đọc tiếp vẫn đúng");
	}

	CHECK(write(w, "12345", 5) == 5, "write");
	errno = 0;
	r = write(w, BADPTR, 10);
	CHECK(r == -1 && errno == EFAULT, "write(ptr=1): r=%zd errno=%s", r, strerror(errno));
	errno = 0;
	r = write(w, NULLPTR, 10);
	CHECK(r == -1 && errno == EFAULT, "write(NULL): r=%zd errno=%s", r, strerror(errno));
	edge = m + ps - 8;		/* 8 byte hợp lệ, phần còn lại lỗi */
	errno = 0;
	r = write(w, edge, 16);
	CHECK(r == -1 && errno == EFAULT, "write vắt qua trang lỗi (16): r=%zd errno=%s", r, strerror(errno));
	errno = 0;
	r = write(w, edge, 200);
	CHECK(r == -1 && errno == EFAULT, "write vắt qua trang lỗi (200): r=%zd errno=%s", r, strerror(errno));
	OK("write với con trỏ 1, NULL, vùng vắt qua trang không hợp lệ -> EFAULT");

	r = read(rd, b, sizeof(b));
	CHECK(r == 5 && !memcmp(b, "12345", 5), "buffer bị thay đổi: read = %zd", r);
	errno = 0;
	CHECK(read(rd, b, 1) == -1 && errno == EAGAIN, "còn byte thừa trong buffer");
	OK("buffer vẫn chỉ chứa đúng '12345' -> write lỗi không làm thay đổi buffer");

	CHECK(write(w, "ABCDEF", 6) == 6, "write");
	errno = 0;
	r = read(rd, BADPTR, 6);
	CHECK(r == -1 && errno == EFAULT, "read(ptr=1): r=%zd errno=%s", r, strerror(errno));
	errno = 0;
	r = read(rd, NULLPTR, 6);
	CHECK(r == -1 && errno == EFAULT, "read(NULL): r=%zd errno=%s", r, strerror(errno));
	errno = 0;
	r = read(rd, m + ps - 3, 6);	/* 3 byte chép được, 3 byte lỗi */
	CHECK(r == -1 && errno == EFAULT, "read vắt qua trang lỗi: r=%zd errno=%s", r, strerror(errno));
	OK("read với con trỏ 1, NULL và vùng vắt qua trang không hợp lệ -> EFAULT");
	r = read(rd, b, sizeof(b));
	CHECK(r == 6 && !memcmp(b, "ABCDEF", 6), "dữ liệu bị mất sau read lỗi: r=%zd", r);
	OK("sau read lỗi, 'ABCDEF' vẫn còn nguyên trong buffer");
	munmap(m, ps);
	return 0;
}

/* TC13: poll() báo đọc được khi có dữ liệu, ghi được khi còn chỗ. */
static int tc13_poll(void)
{
	struct opres res;
	short ev;
	char c;
	int w, rd, rf;
	pid_t pid;

	drain(0);
	rd = dopen(0, O_RDONLY);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	ev = poll_now(rd, POLLIN | POLLOUT);
	CHECK(!(ev & POLLIN) && (ev & POLLOUT), "rỗng: revents=0x%x", ev);
	OK("rỗng: không POLLIN, có POLLOUT (revents=0x%x)", ev);
	CHECK(write(w, "a", 1) == 1, "write");
	ev = poll_now(rd, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && (ev & POLLOUT), "1 byte: revents=0x%x", ev);
	OK("có dữ liệu, còn chỗ: POLLIN|POLLOUT (revents=0x%x)", ev);
	CHECK(write_pat(w, 0, cap - 1) == (ssize_t)(cap - 1), "fill");
	ev = poll_now(w, POLLIN | POLLOUT);
	CHECK((ev & POLLIN) && !(ev & POLLOUT), "đầy: revents=0x%x", ev);
	OK("đầy: POLLIN, không POLLOUT (revents=0x%x)", ev);

	/* poll đang chờ POLLOUT phải được đánh thức khi reader lấy dữ liệu. */
	pid = async_op(OP_POLL, w, NULL, POLLOUT, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "poll(POLLOUT) không chờ khi đầy");
	CHECK(read(rd, &c, 1) == 1, "read");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "poll không trả về");
	CHECK(res.ret == 1 && (res.revents & POLLOUT) && !(res.revents & (POLLERR | POLLNVAL)),
	      "poll ret=%zd revents=0x%x", res.ret, res.revents);
	OK("poll(POLLOUT) đang chờ được đánh thức sau khi đọc 1 byte (%ld ms)", res.elapsed_ms);

	drain(0);
	/* poll đang chờ POLLIN phải được đánh thức khi có writer ghi. */
	pid = async_op(OP_POLL, rd, NULL, POLLIN, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "poll(POLLIN) không chờ khi rỗng");
	CHECK(write(w, "b", 1) == 1, "write");
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "poll không trả về");
	CHECK(res.ret == 1 && (res.revents & POLLIN) && !(res.revents & (POLLERR | POLLNVAL)),
	      "poll ret=%zd revents=0x%x", res.ret, res.revents);
	OK("poll(POLLIN) đang chờ được đánh thức sau write (%ld ms)", res.elapsed_ms);

	drain(0);
	/* poll đang chờ POLLIN phải được đánh thức khi writer cuối cùng đóng. */
	pid = async_op(OP_POLL, rd, NULL, POLLIN, SIG_NONE, &rf);
	CHECK(is_blocked(pid), "poll(POLLIN) không chờ khi rỗng");
	close(w);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0, "poll không thức khi writer cuối đóng");
	CHECK(res.ret == 1 && (res.revents & POLLHUP) &&
	      !(res.revents & (POLLIN | POLLERR | POLLNVAL)),
	      "poll ret=%zd revents=0x%x", res.ret, res.revents);
	OK("poll đang chờ thức khi writer cuối cùng đóng: POLLHUP, không POLLIN (revents=0x%x)",
	   res.revents);
	ev = poll_now(rd, POLLIN);
	CHECK((ev & POLLHUP) && !(ev & POLLIN), "rỗng, không writer: revents=0x%x", ev);
	OK("rỗng và không còn writer: POLLHUP, không POLLIN (revents=0x%x)", ev);
	return 0;
}

/* TC14: hai thiết bị có buffer, lock, wait queue riêng. */
static int tc14_independent(void)
{
	char b[64];
	short ev;
	ssize_t r;
	int w0, r0, w1, r1;

	drain(0);
	drain(1);
	w0 = dopen(0, O_WRONLY);
	r0 = dopen(0, O_RDONLY | O_NONBLOCK);
	w1 = dopen(1, O_WRONLY | O_NONBLOCK);
	r1 = dopen(1, O_RDONLY | O_NONBLOCK);
	CHECK(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0, "open");

	CHECK(write(w0, "dev0data", 8) == 8, "write dev0");
	errno = 0;
	CHECK(read(r1, b, sizeof(b)) == -1 && errno == EAGAIN, "dev1 nhận dữ liệu của dev0");
	CHECK(!(poll_now(r1, POLLIN) & POLLIN), "dev1 báo POLLIN");
	OK("ghi vào sbpipe0 không làm sbpipe1 có dữ liệu");

	CHECK(write_pat(w1, 0, cap) == (ssize_t)cap, "fill dev1");
	ev = poll_now(w0, POLLOUT);
	CHECK(ev & POLLOUT, "dev0 mất POLLOUT khi dev1 đầy");
	r = read(r0, b, sizeof(b));
	CHECK(r == 8 && !memcmp(b, "dev0data", 8), "dev0 đọc được %zd", r);
	OK("sbpipe1 đầy không ảnh hưởng sbpipe0; sbpipe0 vẫn đọc đúng 'dev0data'");
	drain(1);
	return 0;
}

/* TC15: không ngủ khi giữ lock mà phía đánh thức cần (không deadlock). */
#define T15_N 4
static int tc15_nodeadlock(void)
{
	static unsigned char b[1 << 21];
	struct opres res;
	pid_t pids[T15_N], pid;
	int rfs[T15_N], w, rd, rf;
	unsigned char rec[64];
	size_t total = 0;
	long t0;

	memset(rec, 'k', sizeof(rec));
	drain(0);
	rd = dopen(0, O_RDONLY);
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && rd >= 0, "open");

	/* (a) 4 writer ngủ khi đầy; reader vẫn phải lấy được lock để đọc. */
	CHECK(write_pat(w, 0, cap) == (ssize_t)cap, "fill");
	for (int i = 0; i < T15_N; i++)
		pids[i] = async_op(OP_WRITE, w, rec, 64, SIG_NONE, &rfs[i]);
	for (int i = 0; i < T15_N; i++)
		CHECK(is_blocked(pids[i]), "writer %d không ngủ", i);
	OK("%d writer đang ngủ chờ chỗ trống", T15_N);

	pid = async_op(OP_READ, rd, NULL, 64, SIG_NONE, &rf);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0,
	      "reader treo khi writer đang ngủ: writer ngủ trong lúc giữ lock?");
	CHECK(res.ret == 64, "reader nhận %zd", res.ret);
	OK("reader lấy được lock và đọc 64 byte trong %ld ms", res.elapsed_ms);
	total = 64;

	t0 = now_ms();
	while (total < cap + T15_N * 64 && now_ms() - t0 < 2 * WAKE_MS) {
		ssize_t r = read(rd, b, sizeof(b));

		if (r <= 0)
			break;
		total += r;
	}
	CHECK(total == cap + T15_N * 64, "chỉ đọc được %zu / %zu byte", total, cap + T15_N * 64);
	for (int i = 0; i < T15_N; i++) {
		CHECK(get_result(pids[i], rfs[i], WAKE_MS, &res) == 0, "writer %d treo", i);
		CHECK(res.ret == 64, "writer %d trả %zd", i, res.ret);
	}
	OK("cả %d writer được đánh thức, tổng %zu byte đọc đủ", T15_N, total);

	/* (b) 4 reader ngủ khi rỗng; writer vẫn phải ghi được và đóng được. */
	for (int i = 0; i < T15_N; i++)
		pids[i] = async_op(OP_READ, rd, NULL, 64, SIG_NONE, &rfs[i]);
	for (int i = 0; i < T15_N; i++)
		CHECK(is_blocked(pids[i]), "reader %d không ngủ", i);
	pid = async_op(OP_WRITE, w, "abcd", 4, SIG_NONE, &rf);
	CHECK(get_result(pid, rf, WAKE_MS, &res) == 0,
	      "writer treo khi reader đang ngủ: reader ngủ trong lúc giữ lock?");
	CHECK(res.ret == 4, "writer trả %zd", res.ret);
	close(w);	/* writer cuối đóng: các reader còn lại nhận EOF */
	total = 0;
	for (int i = 0; i < T15_N; i++) {
		CHECK(get_result(pids[i], rfs[i], WAKE_MS, &res) == 0, "reader %d treo", i);
		CHECK(res.ret >= 0, "reader %d lỗi", i);
		total += res.ret;
	}
	CHECK(total == 4, "tổng byte reader nhận = %zu", total);
	OK("writer ghi được khi %d reader đang ngủ; tất cả reader kết thúc, tổng 4 byte", T15_N);
	/* Hai ngưỡng chờ khác nhau trên cùng hàng đợi. */
	w = dopen(0, O_WRONLY);
	CHECK(w >= 0 && write_pat(w, 0, cap) == (ssize_t)cap, "fill mixed");
	pids[0] = async_op(OP_WRITE, w, rec, 64, SIG_NONE, &rfs[0]);
	CHECK(is_blocked(pids[0]), "writer 64 không chờ");
	pids[1] = async_op(OP_WRITE, w, "X", 1, SIG_NONE, &rfs[1]);
	CHECK(is_blocked(pids[1]), "writer 1 không chờ");
	CHECK(read(rd, b, 1) == 1 && b[0] == pat(0), "đọc 1 byte");
	CHECK(!get_result(pids[1], rfs[1], WAKE_MS, &res) && res.ret == 1, "writer 1 không tiến triển");
	CHECK(is_blocked(pids[0]), "writer 64 đã ghi khi chưa đủ chỗ");
	CHECK(read_full(rd, b, cap) == (ssize_t)cap && b[cap - 1] == 'X', "sai dữ liệu writer 1");
	CHECK(!get_result(pids[0], rfs[0], WAKE_MS, &res) && res.ret == 64, "writer 64 không thức");
	CHECK(read(rd, b, 64) == 64 && !memcmp(b, rec, 64), "sai dữ liệu writer 64");
	OK("writer 1 ghi trước khi chỉ trống 1 byte, writer 64 ghi đủ sau khi có chỗ");
	return 0;
}

/* TC17: dung lượng buffer đúng bằng tham số capacity. */
static int tc17_capacity(void)
{
	static unsigned char b[1000];
	size_t total = 0;
	ssize_t r;
	int w;

	drain(0);
	w = dopen(0, O_WRONLY | O_NONBLOCK);
	CHECK(w >= 0, "open");
	memset(b, 'c', sizeof(b));
	while ((r = write(w, b, sizeof(b))) > 0)
		total += r;
	CHECK(r == -1 && errno == EAGAIN, "write cuối: r=%zd errno=%s", r, strerror(errno));
	CHECK(total == cap, "ghi được %zu byte, capacity = %zu", total, cap);
	OK("ghi được đúng %zu byte = capacity, sau đó EAGAIN", total);
	drain(0);
	return 0;
}

/* ------------------------------------------------------------------ runner */

struct test {
	const char *id;
	const char *name;
	int (*fn)(void);
	int timeout_s;
};

static const struct test tests[] = {
	{ "TC02", "lseek()/pread() -> ESPIPE",                       tc02_lseek,        30 },
	{ "TC03", "read() có dữ liệu: FIFO, xóa byte đã đọc",        tc03_read_data,    30 },
	{ "TC04", "read() rỗng, còn writer: ngủ tới khi có dữ liệu", tc04_read_block,   30 },
	{ "TC05", "read() rỗng, không còn writer: trả 0",            tc05_read_eof,     30 },
	{ "TC06", "write() còn chỗ: ghi tối đa, trả số byte",        tc06_write_space,  30 },
	{ "TC07", "write() đầy: ngủ tới khi có chỗ",                 tc07_write_block,  30 },
	{ "TC08", "write() <= 64 byte nguyên tử (tất định)",         tc08_write_atomic, 30 },
	{ "TC09", "write() <= 64 byte không trộn lẫn (8 tiến trình)",tc09_interleave,  300 },
	{ "TC10", "O_NONBLOCK -> EAGAIN",                            tc10_nonblock,     30 },
	{ "TC11", "tín hiệu khi đang ngủ -> -ERESTARTSYS",           tc11_signal,       45 },
	{ "TC12", "con trỏ user lỗi -> EFAULT, buffer không đổi",    tc12_efault,       30 },
	{ "TC13", "poll(): POLLIN/POLLOUT/POLLHUP + đánh thức",      tc13_poll,         45 },
	{ "TC14", "hai thiết bị độc lập",                            tc14_independent,  30 },
	{ "TC15", "không ngủ khi giữ lock (không deadlock)",         tc15_nodeadlock,   60 },
	{ "TC17", "dung lượng = tham số capacity",                   tc17_capacity,     30 },
};
#define NTESTS (int)(sizeof(tests) / sizeof(tests[0]))

static int run_one(const struct test *t)
{
	int st, pass;
	pid_t pid;
	long t0 = now_ms();

	printf("[%s] %s\n", t->id, t->name);
	pid = fork();
	if (pid < 0) {
		printf("    FAIL: fork: %s\nRESULT %s FAIL\n", strerror(errno), t->id);
		return 1;
	}
	if (pid == 0) {
		if (setpgid(0, 0)) {
			perror("setpgid child");
			_exit(1);
		}
		_exit(t->fn() ? 1 : 0);
	}
	if (setpgid(pid, pid) && errno != ESRCH && getpgid(pid) != pid) {
		perror("setpgid parent");
		kill(pid, SIGKILL);
		(void)wait_timeout(pid, 1000, &st);
		return 1;
	}
	if (wait_timeout(pid, t->timeout_s * 1000, &st)) {
		kill(-pid, SIGKILL);
		if (wait_timeout(pid, 2000, &st))
			printf("    FAIL: chưa thu hồi được PID %d sau SIGKILL\n", (int)pid);
		msleep(200);
		printf("    FAIL: quá %d s chưa xong (driver treo / deadlock?)\n", t->timeout_s);
		printf("RESULT %s FAIL\n", t->id);
		return 1;
	}
	kill(-pid, SIGKILL);	/* dọn các tiến trình cháu còn sót */
	msleep(50);
	pass = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf("RESULT %s %s (%ld ms)\n", t->id, pass ? "PASS" : "FAIL", now_ms() - t0);
	return !pass;
}

static void read_capacity(void)
{
	FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");
	unsigned long v;

	if (f) {
		if (fscanf(f, "%lu", &v) != 1 || v < 64 || v > (1UL << 20)) {
			fprintf(stderr, "capacity không hợp lệ\n");
			exit(2);
		}
		cap = v;
		fclose(f);
	} else {
		perror("đọc capacity");
		exit(2);
	}
}

int main(int argc, char **argv)
{
	int fails = 0, ran = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		fprintf(stderr, "usage: %s all | list | TCxx...\n", argv[0]);
		return 2;
	}
	if (!strcmp(argv[1], "list")) {
		for (int i = 0; i < NTESTS; i++)
			printf("%s  %s\n", tests[i].id, tests[i].name);
		return 0;
	}
	signal(SIGPIPE, SIG_IGN);
	read_capacity();
	printf("sbtest: capacity = %zu\n", cap);
	for (int i = 0; i < NTESTS; i++) {
		int want = !strcmp(argv[1], "all");

		for (int a = 1; a < argc && !want; a++)
			want = !strcmp(argv[a], tests[i].id);
		if (!want)
			continue;
		ran++;
		fails += run_one(&tests[i]);
	}
	if (!ran) {
		fprintf(stderr, "không có test nào khớp\n");
		return 2;
	}
	return fails ? 1 : 0;
}
