/* One-shot native-read test of a dedicated Android pinned-image allocation.
 * A boot argument commits to the SHA-256 of the live USB manifest. The boot
 * image carries no extents; absent the manifest this code performs no reads.
 * The extent-backed device is published read-only after checksum and APFS validation. */
#include <libkern/crypto/sha2.h>
#include <miscfs/apfs/apfs_lib.h>
#include <miscfs/apfs/apfs_write.h>

#define DATA_PROBE_HEADER 72u
#define DATA_PROBE_MAX_EXTENTS 128u
#define DATA_PROBE_BYTES (64ULL << 20)
#define DATA_PROBE_CHUNK (256u << 10)
#define DATA_PROBE_WRITE_TRAILER 40u
#define DATA_PROBE_MAX (DATA_PROBE_HEADER + DATA_PROBE_MAX_EXTENTS * 16u + DATA_PROBE_WRITE_TRAILER)
#define DATA_PROBE_MODE_READ 0u
#define DATA_PROBE_MODE_WRITE 1u
#define DATA_PROBE_MODE_WRITTEN 2u

static uint8_t ufs_data_manifest[DATA_PROBE_MAX];
static bool ufs_data_consumed;
static uint32_t ufs_data_userpart;
static const char ufs_data_canary_before[] = "HakiOS persistent Data probe, Klee, 64 MiB\n";
static const char ufs_data_canary_after[] = "HakiOS persistent Data write, Klee, 64 MiB\n";

struct ufs_data_write_test {
	uint64_t logical;
	bool called;
	uint8_t expected[4096];
};

static uint64_t
ufs_data_le(const uint8_t *p, unsigned bytes)
{
	uint64_t value = 0;
	for (unsigned i = 0; i < bytes; i++) {
		value |= (uint64_t)p[i] << (8 * i);
	}
	return value;
}

/* Translate logical bytes of the proven image, crossing extent boundaries
 * as needed. Each extent was checked in full before making this readable. */
static int
ufs_data_read(uint64_t offset, uint8_t *dst, uint64_t len)
{
	const uint8_t *m = ufs_data_manifest;
	uint64_t logical = 0;

	if (!os_atomic_load(&ufs_data_readable, acquire) || !ufs_native_on || ufs_closing) {
		return ENXIO;
	}
	if (offset > DATA_PROBE_BYTES || len > DATA_PROBE_BYTES - offset) {
		return EINVAL;
	}
	uint32_t count = (uint32_t)ufs_data_le(m + 32, 4);
	for (uint32_t i = 0; i < count && len > 0; i++) {
		const uint8_t *e = m + DATA_PROBE_HEADER + i * 16;
		uint64_t physical = ufs_data_le(e, 8), extent_len = ufs_data_le(e + 8, 8);
		if (offset < logical + extent_len) {
			uint64_t within = offset - logical, take = MIN(extent_len - within, len);
			int error = ufs_read_native(ufs_data_userpart, physical + within, dst, take);
			if (error) {
				return error;
			}
			offset += take;
			dst += take;
			len -= take;
		}
		logical += extent_len;
	}
	return len == 0 ? 0 : EIO;
}

static int
ufs_data_apfs_read(__unused void *ctx, uint64_t offset, void *dst, size_t len)
{
	return ufs_data_read(offset, dst, len);
}

/* APFS can request exactly the approved canary's full block, once. Resolve
 * it through the already verified image extents before opening a UFS lease. */
static int
ufs_data_apfs_write(void *ctx, uint64_t offset, const void *src, size_t len)
{
	struct ufs_data_write_test *test = ctx;
	const uint8_t *m = ufs_data_manifest;
	uint64_t logical = 0;
	uint32_t count = (uint32_t)ufs_data_le(m + 32, 4), part = ufs_data_userpart;

	if (!test || test->called || offset != test->logical || offset % 4096 || len != 4096 ||
	    offset > DATA_PROBE_BYTES - len || memcmp(src, test->expected, len) != 0 ||
	    !os_atomic_load(&ufs_data_readable, acquire) || !ufs_native_on || ufs_closing ||
	    ufshc_can_write() || part >= ufs_parts || ufs_lun[part] == 0xff) {
		return EPERM;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = m + DATA_PROBE_HEADER + i * 16;
		uint64_t physical = ufs_data_le(e, 8), extent_len = ufs_data_le(e + 8, 8);
		if (offset >= logical && offset < logical + extent_len) {
			uint64_t within = offset - logical;
			if (len > extent_len - within || physical + within > ufs_part_bytes(part) - len ||
			    ufs_lun_offset[part] % 4096 || ufs_lun_offset[part] > UINT64_MAX - physical - within) {
				return EINVAL;
			}
			uint64_t lba = (ufs_lun_offset[part] + physical + within) / 4096;
			test->called = true;
			darwin_say("ufs data probe: write lease LUN %u one LBA %llu (image block %llu)\n",
			    ufs_lun[part], lba, offset / 4096);
			return ufshc_probe_write_block(ufs_lun[part], lba, src);
		}
		logical += extent_len;
	}
	return EINVAL;
}

/* The seed has a fixed canary file. For an explicit write test, the host
 * commits to both the old image and the expected changed image, as well as
 * this one logical block. APFS independently resolves and checks ownership. */
static int
ufs_data_apfs_check(uint32_t mode, uint64_t write_block)
{
	const char *canary = mode == DATA_PROBE_MODE_WRITTEN ? ufs_data_canary_after : ufs_data_canary_before;
	const size_t canary_len = sizeof(ufs_data_canary_before) - 1;
	struct apfs_dev dev = { .size = DATA_PROBE_BYTES, .read = ufs_data_apfs_read };
	struct apfs_nx *nx = kalloc_type(struct apfs_nx, Z_WAITOK | Z_ZERO);
	struct apfs_vol *vol = kalloc_type(struct apfs_vol, Z_WAITOK | Z_ZERO);
	struct ufs_data_write_test *test = NULL;
	struct apfs_inode ino;
	uint64_t id;
	uint8_t type;
	char data[sizeof(ufs_data_canary_before)];
	size_t got = 0;
	int error = ENOMEM;

	if (!nx || !vol) {
		goto out;
	}
	if (mode == DATA_PROBE_MODE_WRITE) {
		test = kalloc_type(struct ufs_data_write_test, Z_WAITOK | Z_ZERO);
		if (!test) goto out;
		dev.ctx = test;
		dev.write = ufs_data_apfs_write;
	}
	error = apfs_nx_open(nx, &dev);
	if (error) goto out;
	error = apfs_vol_open(nx, 0, vol);
	if (!error && strcmp(vol->name, "Data")) error = EINVAL;
	if (!error) error = apfs_path_lookup(vol, "/validation.txt", &id, &type);
	if (!error) error = apfs_inode_get(vol, id, &ino);
	if (!error) error = apfs_read_file(vol, &ino, NULL, 0, data, sizeof(data), &got);
	if (!error && (got != canary_len || ino.size != canary_len || memcmp(data, canary, got) != 0)) error = EINVAL;
	if (!error && test) {
		uint64_t block;
		error = apfs_file_in_place(vol, &ino, &block);
		if (!error && (nx->block_size != 4096 || block != write_block || block >= DATA_PROBE_BYTES / 4096)) error = EINVAL;
		if (!error) {
			test->logical = block * 4096;
			error = ufs_data_read(test->logical, test->expected, sizeof(test->expected));
		}
		if (!error && memcmp(test->expected, ufs_data_canary_before, canary_len) != 0) error = EINVAL;
		if (!error) {
			struct apfs_write_report report;
			memcpy(test->expected, ufs_data_canary_after, canary_len);
			error = apfs_write_in_place(vol, id, 0, ufs_data_canary_after, canary_len, &report);
			if (!error && (!test->called || report.calls != 1 || report.blocks != 1 || report.first_block != block || ufshc_can_write())) error = EIO;
		}
		if (!error) {
			got = 0;
			error = apfs_read_file(vol, &ino, NULL, 0, data, sizeof(data), &got);
			if (!error && (got != canary_len || memcmp(data, ufs_data_canary_after, got) != 0)) error = EIO;
		}
	}
	apfs_nx_close(nx);
out:
	if (test) kfree_type(struct ufs_data_write_test, test);
	if (vol) kfree_type(struct apfs_vol, vol);
	if (nx) kfree_type(struct apfs_nx, nx);
	return error;
}

static int
ufs_data_digest(uint32_t part, uint8_t digest[SHA256_DIGEST_LENGTH])
{
	const uint8_t *m = ufs_data_manifest;
	uint32_t count = (uint32_t)ufs_data_le(m + 32, 4);
	SHA256_CTX sha;
	int error = 0;
	uint8_t *buf = kalloc_data(DATA_PROBE_CHUNK, Z_WAITOK);
	if (!buf) return ENOMEM;
	SHA256_Init(&sha);
	for (uint32_t i = 0; i < count && error == 0; i++) {
		const uint8_t *e = m + DATA_PROBE_HEADER + i * 16;
		uint64_t at = ufs_data_le(e, 8), left = ufs_data_le(e + 8, 8);
		while (left && error == 0) {
			uint32_t len = (uint32_t)MIN(left, DATA_PROBE_CHUNK);
			error = ufs_read_native(part, at, buf, len);
			if (!error) SHA256_Update(&sha, buf, len);
			left -= len;
			at += len;
		}
	}
	SHA256_Final(digest, &sha);
	kfree_data(buf, DATA_PROBE_CHUNK);
	return error;
}

static void
ufs_data_probe_worker(__unused void *arg, __unused wait_result_t wr)
{
	const uint8_t *m = ufs_data_manifest;
	uint64_t first = ufs_data_le(m + 8, 8), blocks = ufs_data_le(m + 16, 8);
	uint32_t count = (uint32_t)ufs_data_le(m + 32, 4), part = ufs_entry("userdata");
	uint32_t mode = (uint32_t)ufs_data_le(m + 36, 4);
	const uint8_t *trailer = m + DATA_PROBE_HEADER + count * 16;
	uint64_t write_block = mode == DATA_PROBE_MODE_WRITE ? ufs_data_le(trailer, 8) : 0;
	uint64_t total = 0;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	int error = 0;

	if (!ufs_ready || !ufs_standalone_mode || !ufs_native_on || part >= ufs_parts ||
	    ufs_lun[part] == 0xff || ufs_parts_tbl[part].block_size != 4096 ||
	    ufs_parts_tbl[part].start_lba != first || ufs_parts_tbl[part].blocks != blocks ||
	    ufs_data_le(m + 24, 8) != DATA_PROBE_BYTES || blocks > UINT64_MAX / 4096) {
		darwin_say("ufs data probe: REFUSED (userdata geometry or native driver)\n");
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = m + DATA_PROBE_HEADER + i * 16;
		uint64_t at = ufs_data_le(e, 8), len = ufs_data_le(e + 8, 8);
		if (at == 0 || len == 0 || (at | len) % 4096 || at > blocks * 4096 ||
		    len > blocks * 4096 - at || len > DATA_PROBE_BYTES - total) {
			darwin_say("ufs data probe: REFUSED (extent bounds)\n");
			return;
		}
		for (uint32_t j = 0; j < i; j++) {
			const uint8_t *p = m + DATA_PROBE_HEADER + j * 16;
			uint64_t previous = ufs_data_le(p, 8), previous_len = ufs_data_le(p + 8, 8);
			if (at < previous + previous_len && previous < at + len) {
				darwin_say("ufs data probe: REFUSED (overlapping extents)\n");
				return;
			}
		}
		total += len;
	}
	if (total != DATA_PROBE_BYTES) {
		darwin_say("ufs data probe: REFUSED (incomplete image)\n");
		return;
	}
	error = ufs_data_digest(part, digest);
	if (error != 0 || memcmp(digest, m + 40, sizeof(digest)) != 0) {
		darwin_say("ufs data probe: native SHA-256 MISMATCH or read error (%d)\n", error);
		return;
	}
	darwin_say("ufs data probe: native SHA-256 MATCH (%u extents, %llu bytes)\n", count, total);
	uint32_t probe = ufs_entry("hakios_probe");
	if (probe >= ufs_parts || !(ufs_parts_tbl[probe].flags & BLOCK_PART_DATA_PROBE)) {
		darwin_say("ufs data probe: REFUSED (no reserved read-only device)\n");
		return;
	}
	ufs_data_userpart = part;
	os_atomic_store(&ufs_data_readable, true, release);
	error = ufs_data_apfs_check(mode, write_block);
	if (error) {
		os_atomic_store(&ufs_data_readable, false, release);
		darwin_say("ufs data probe: APFS canary FAILED (%d)\n", error);
		return;
	}
	if (mode == DATA_PROBE_MODE_WRITE) {
		error = ufs_data_digest(part, digest);
		if (error || memcmp(digest, trailer + 8, sizeof(digest)) != 0 || ufshc_can_write()) {
			os_atomic_store(&ufs_data_readable, false, release);
			darwin_say("ufs data probe: post-write SHA-256 MISMATCH or lease error (%d)\n", error);
			return;
		}
		darwin_say("ufs data probe: APFS canary write and post-image SHA-256 MATCH, one block flushed\n");
	}
	void *block = devfs_make_node(makedev(ufs_bmajor, probe), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0440, "ufs_hakios_probe");
	void *raw = devfs_make_node(makedev(ufs_cmajor, probe), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0440, "rufs_hakios_probe");
	if (!block || !raw) {
		if (block) devfs_remove(block);
		if (raw) devfs_remove(raw);
		os_atomic_store(&ufs_data_readable, false, release);
		darwin_say("ufs data probe: REFUSED (device publication failed)\n");
		return;
	}
	darwin_say("ufs data probe: APFS Data canary MATCH, published /dev/ufs_hakios_probe read-only\n");
}

/* Physical USB log channel receives only a manifest committed in the boot
 * argument. Hash before copying or scheduling. One accepted request per run. */
void
darwin_ufs_data_probe_submit(const uint8_t *data, uint32_t len)
{
	char expected[65] = {0}, actual[65];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	SHA256_CTX sha;
	thread_t thread;

	if (len < DATA_PROBE_HEADER || len > DATA_PROBE_MAX || memcmp(data, "HKDPRB01", 8) != 0 ||
	    !PE_parse_boot_arg_str("ufs_data_probe", expected, sizeof(expected)) || strlen(expected) != 64) {
		return;
	}
	uint32_t count = (uint32_t)ufs_data_le(data + 32, 4), mode = (uint32_t)ufs_data_le(data + 36, 4);
	uint32_t allow_write = 0, root_rw = 0, ufs_write = 0;
	PE_parse_boot_argn("ufs_data_probe_write", &allow_write, sizeof(allow_write));
	PE_parse_boot_argn("root_rw", &root_rw, sizeof(root_rw));
	PE_parse_boot_argn("ufs_write", &ufs_write, sizeof(ufs_write));
	if (count == 0 || count > DATA_PROBE_MAX_EXTENTS || mode > DATA_PROBE_MODE_WRITTEN ||
	    len != DATA_PROBE_HEADER + count * 16 + (mode == DATA_PROBE_MODE_WRITE ? DATA_PROBE_WRITE_TRAILER : 0) ||
	    (mode == DATA_PROBE_MODE_WRITE ? allow_write != 1 : allow_write != 0) || root_rw || ufs_write) {
		return;
	}
	SHA256_Init(&sha);
	SHA256_Update(&sha, data, len);
	SHA256_Final(digest, &sha);
	for (unsigned i = 0; i < sizeof(digest); i++) {
		snprintf(actual + i * 2, 3, "%02x", digest[i]);
	}
	if (memcmp(actual, expected, 64) != 0 || !os_atomic_cmpxchg(&ufs_data_consumed, false, true, relaxed)) {
		return;
	}
	memcpy(ufs_data_manifest, data, len);
	if (kernel_thread_start(ufs_data_probe_worker, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		darwin_say("ufs data probe: REFUSED (worker start failed)\n");
	}
}
