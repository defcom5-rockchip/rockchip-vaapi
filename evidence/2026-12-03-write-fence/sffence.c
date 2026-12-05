// sffence.c - test the busy-buffer path of the 4.6.0 write fence: on a dma-buf that GPU readers still
// hold, put a vgem fence on as a READ fence, then export everything and import it back as WRITE fences
// (DMA_BUF_IOCTL_EXPORT/IMPORT_SYNC_FILE, Linux 6.0+). A vgem READ fence stands in for the GPU reader.
// usage: sffence <vgem node> [<other DRM node>]   (as vgemfence: the buffer comes from the other node if given)
// build: gcc -O2 -Wall -static -o sffence sffence.c   (helpers from the vgemfence test of 2026-12-03)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/vgem_drm.h>
#include <linux/dma-heap.h>

/* Copy of include/uapi/drm/panthor_drm.h:640 (struct) and :102 (ioctl id 5) of the 7.5 kernel tree. */
struct pan_bo_create { __u64 size; __u32 flags, exclusive_vm_id, handle, pad; };
#define PAN_BO_CREATE DRM_IOWR(DRM_COMMAND_BASE + 5, struct pan_bo_create)

#define BUF_SIZE (64 * 64 * 4)
static int fails;

static void step(int ok, const char *fmt, ...)
{
	va_list ap;
	if (!ok)
		fails++;
	printf("%s  ", ok ? "PASS" : "FAIL");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char *drvname(int fd, char *buf, size_t len)
{
	struct drm_version v = { .name = buf, .name_len = len - 1 };
	memset(buf, 0, len);
	return ioctl(fd, DRM_IOCTL_VERSION, &v) ? "?" : buf;
}

static __u32 dumb(int fd)
{
	struct drm_mode_create_dumb d = { .width = 64, .height = 64, .bpp = 32 };
	return ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d) ? 0 : d.handle;
}

static int export_fd(int fd, __u32 handle)
{
	struct drm_prime_handle p = { .handle = handle, .flags = DRM_CLOEXEC | DRM_RDWR };
	if (!handle || ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p))
		return -1;
	return p.fd;
}

/* Returns a dma-buf fd and says in *what where the buffer came from. */
static int get_dmabuf(int vg, const char *other, const char **what)
{
	static char name[64], desc[160];
	int fd, buf;
	if (other) {
		struct pan_bo_create bo = { .size = BUF_SIZE };
		*what = other;
		fd = open(other, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			return -1;
		if (!strcmp(drvname(fd, name, sizeof(name)), "panthor"))
			buf = export_fd(fd, ioctl(fd, PAN_BO_CREATE, &bo) ? 0 : bo.handle);
		else
			buf = export_fd(fd, dumb(fd));
		snprintf(desc, sizeof(desc), "buffer from %s (driver %s), foreign to vgem", other, name);
		*what = desc;
		return buf;	/* the other node stays open on purpose */
	}
	buf = export_fd(vg, dumb(vg));
	*what = "vgem's own dumb buffer (not a foreign import)";
	if (buf < 0) {
		struct dma_heap_allocation_data a = { .len = BUF_SIZE, .fd_flags = O_RDWR | O_CLOEXEC };
		fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
		if (fd >= 0 && !ioctl(fd, DMA_HEAP_IOCTL_ALLOC, &a))
			buf = a.fd;
		*what = "buffer from /dev/dma_heap/system, foreign to vgem";
	}
	return buf;
}

static int attach(int vg, __u32 handle, __u32 flags, __u32 *fence)
{
	struct drm_vgem_fence_attach a = { .handle = handle, .flags = flags };
	if (ioctl(vg, DRM_IOCTL_VGEM_FENCE_ATTACH, &a))
		return -errno;
	*fence = a.out_fence;
	return 0;
}

static int sig(int vg, __u32 fence)
{
	struct drm_vgem_fence_signal s = { .fence = fence };
	return ioctl(vg, DRM_IOCTL_VGEM_FENCE_SIGNAL, &s) ? -errno : 0;
}

/* Which of POLLIN/POLLOUT the dma-buf reports. Waits up to ms for "want". */
static int ready(int buf, int want, int ms)
{
	double end = now() + ms / 1e3;
	struct pollfd p = { .fd = buf };
	int got, left;
	for (;;) {
		left = (end - now()) * 1e3;
		if (want && left > 0) {		/* sleep in poll() until the fence wakes us */
			p.events = want;
			poll(&p, 1, left);
		}
		p.events = POLLIN | POLLOUT;
		p.revents = 0;
		poll(&p, 1, 0);
		got = p.revents & (POLLIN | POLLOUT);
		if ((got & want) == want || now() >= end)
			return got;
	}
}

static const char *rw(int got)
{
	static const char *s[] = { "none", "POLLIN", "POLLOUT", "POLLIN|POLLOUT" };
	return s[(got & POLLIN ? 1 : 0) + (got & POLLOUT ? 2 : 0)];
}


#include <linux/dma-buf.h>
#include <sys/utsname.h>
static int xport(int buf, __u32 flags)		/* sync_file of the buffer's fences as a writer (WRITE) or reader (READ) sees them */
{
	struct dma_buf_export_sync_file e = { .flags = flags, .fd = -1 };
	return ioctl(buf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &e) ? -errno : e.fd;
}
static int iport(int buf, int sf, __u32 flags)
{
	struct dma_buf_import_sync_file i = { .flags = flags, .fd = sf };
	return ioctl(buf, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &i) ? -errno : 0;
}
static int sf_ready(int sf, int ms)		/* 1 = the sync_file is signalled within ms */
{
	struct pollfd p = { .fd = sf, .events = POLLIN };
	return poll(&p, 1, ms) > 0 && (p.revents & POLLIN);
}
/* The driver's busy path (fence_attach_sf), minus the logging: returns our fence id, *snap = the readers' sync_file. */
static int busy_path(int vg, int buf, __u32 handle, __u32 *ours, int *snap)
{
	int all, r;
	*snap = xport(buf, DMA_BUF_SYNC_WRITE);
	if (*snap < 0)
		return *snap;
	r = attach(vg, handle, 0, ours);		/* READ */
	if (r) {
		close(*snap);
		return r;
	}
	all = xport(buf, DMA_BUF_SYNC_WRITE);
	if (all < 0)
		return all;
	r = iport(buf, all, DMA_BUF_SYNC_WRITE);
	close(all);
	return r;
}

int main(int argc, char **argv)
{
	const char *what = "";
	struct drm_prime_handle imp = { 0 };
	struct drm_gem_close gc = { 0 };
	struct utsname u;
	__u32 rd = 0, f = 0, w = 0, x = 0;
	char name[64];
	int vg, buf, r, got, snap = -1, nr;
	double t, tsum = 0, tmax = 0;
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: %s <vgem node> [<other DRM node>]\n", argv[0]);
		return 2;
	}
	uname(&u);
	printf("kernel %s\n", u.release);
	vg = open(argv[1], O_RDWR | O_CLOEXEC);
	step(vg >= 0 && !strcmp(drvname(vg, name, sizeof(name)), "vgem"), "1 open %s, driver \"%s\" (want vgem)", argv[1], vg >= 0 ? name : strerror(errno));
	if (fails)
		return 1;
	buf = get_dmabuf(vg, argc == 3 ? argv[2] : NULL, &what);
	step(buf >= 0, "2 dma-buf fd %d: %s", buf, what);
	imp.fd = buf;
	r = buf >= 0 ? ioctl(vg, DRM_IOCTL_PRIME_FD_TO_HANDLE, &imp) : -1;
	step(!r, "3 PRIME_FD_TO_HANDLE: handle %u", imp.handle);
	if (fails)
		return 1;

	r = attach(vg, imp.handle, 0, &rd);
	step(!r, "4 a GPU reader of the previous picture (stand-in: vgem READ fence %u)", rd);
	r = attach(vg, imp.handle, VGEM_FENCE_WRITE, &w);
	step(r == -EBUSY, "5 the driver's direct WRITE attach: %s (want EBUSY: the busy case)", r ? strerror(-r) : "accepted");
	r = busy_path(vg, buf, imp.handle, &f, &snap);
	step(!r, "6 busy path: snapshot fd %d, our READ fence %u, export-all + import as WRITE: %s", snap, f, r ? strerror(-r) : "ok");
	if (fails)
		return 1;
	step(!sf_ready(snap, 0), "7 the snapshot is not signalled while the reader runs (want pending)");
	got = ready(buf, 0, 0);
	step(!(got & POLLIN), "8 a NEW reader must wait now: buffer poll %s (want no POLLIN)", rw(got));
	nr = xport(buf, DMA_BUF_SYNC_READ);
	step(nr >= 0 && !sf_ready(nr, 0), "9 what a new GPU reader waits for (READ export, fd %d): pending (want pending)", nr);
	r = sig(vg, rd);
	step(!r && sf_ready(snap, 1000), "10 the old reader finishes: the snapshot signals, the copy may start (want signalled)");
	got = ready(buf, 0, 0);
	step(!(got & POLLIN), "11 ...but new readers still wait for our fence: buffer poll %s (want no POLLIN)", rw(got));
	step(!sf_ready(nr, 0), "12 the new reader's sync_file is still pending (want pending)");
	r = sig(vg, f);
	got = ready(buf, POLLIN | POLLOUT, 1000);
	step(!r && got == (POLLIN | POLLOUT) && sf_ready(nr, 0), "13 copy done, our fence signalled: buffer poll %s, new reader released (want POLLIN|POLLOUT)", rw(got));
	close(nr);
	close(snap);
	r = attach(vg, imp.handle, VGEM_FENCE_WRITE, &w);
	step(!r, "14 the next picture's direct WRITE attach on the same buffer: %s (want accepted)", r ? strerror(-r) : "accepted");
	r = busy_path(vg, buf, imp.handle, &x, &snap);
	step(r == -EBUSY, "15 busy path while a WRITE fence is pending: %s (want EBUSY: the driver then copies unfenced)", r ? strerror(-r) : "accepted");
	r = sig(vg, w);
	got = ready(buf, POLLIN | POLLOUT, 1000);
	step(!r && got == (POLLIN | POLLOUT), "16 signal it: buffer poll %s (want POLLIN|POLLOUT)", rw(got));

	for (int i = 0; i < 200; i++) {		/* the decoder-side cost of a busy picture, as in the driver */
		attach(vg, imp.handle, 0, &rd);
		t = now();
		r = attach(vg, imp.handle, VGEM_FENCE_WRITE, &w);
		if (!r) {
			step(0, "17 round %d: direct WRITE attach accepted while a reader is pending", i);
			sig(vg, w);
			sig(vg, rd);
			break;
		}
		if (r == -EBUSY)
			r = busy_path(vg, buf, imp.handle, &f, &snap);
		t = (now() - t) * 1e6;
		if (r) {
			step(0, "17 busy path, round %d: %s", i, strerror(-r));
			break;
		}
		tsum += t;
		if (t > tmax)
			tmax = t;
		sig(vg, rd);
		if (!sf_ready(snap, 1000))
			step(0, "17 round %d: snapshot did not signal", i);
		sig(vg, f);
		close(snap);
	}
	got = ready(buf, POLLIN | POLLOUT, 1000);
	step(got == (POLLIN | POLLOUT), "17 200 busy pictures: decoder-side cost mean %.1f us, max %.1f us; buffer idle after (%s)", tsum / 200, tmax, rw(got));

	gc.handle = imp.handle;
	ioctl(vg, DRM_IOCTL_GEM_CLOSE, &gc);
	close(buf);
	close(vg);
	printf("%s: %d step(s) failed\n", fails ? "RESULT FAIL" : "RESULT PASS", fails);
	return !!fails;
}
