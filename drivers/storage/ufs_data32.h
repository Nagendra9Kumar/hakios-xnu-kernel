/* Native, extent-backed Data device. The host validates F2FS pinning and the
 * mapper geometry during the current Android session, commits to a manifest
 * in the boot args, and sends that manifest live before the early Data mount.
 * No write window exists until the complete map and APFS identity pass. */
#include <libkern/crypto/sha2.h>
#include <miscfs/apfs/apfs_lib.h>

#define DATA32_BYTES (32ULL << 30)
#define DATA32_HEADER 96u
#define DATA32_MAX (DATA32_HEADER + UFSHC_DATA_MAX_WINDOWS * 8u)
#define DATA32_WAITING 0u
#define DATA32_VALIDATING 1u
#define DATA32_READY 2u
#define DATA32_FAILED 3u
#define DATA32_VERIFY_OFF 0u
#define DATA32_VERIFY_EDGES 1u
#define DATA32_VERIFY_ALL 2u

/*
 * Write verification for the Data lease. Every write piece is read back from the medium through the
 * native read path and compared with the bytes handed to the controller: the first and last block by
 * default (ufs_verify=1), every block with ufs_verify=2, nothing with ufs_verify=0. After each
 * SYNCHRONIZE CACHE the last block written before it is read back once more, which is the one check
 * that the flush reached the flash. A mismatch is logged with both offsets and fails the write or the
 * flush (EIO), never silent; nothing here changes what is written or where.
 */
struct data32_extent {
	uint64_t logical, physical, length; /* bytes, all 4096 aligned */
};
static struct data32_extent data32_extents[UFSHC_DATA_MAX_WINDOWS];
static uint8_t data32_manifest[DATA32_MAX];
static uint32_t data32_received, data32_count, data32_userpart;
static uint32_t data32_state, data32_verify;
static uint64_t data32_writes_checked, data32_flush_checks, data32_verify_failures;
static LCK_MTX_DECLARE(data32_lock, &ufs_lck_grp);
static LCK_MTX_DECLARE(data32_verify_lock, &ufs_lck_grp);
static struct {
	bool valid;
	uint64_t physical;
	uint8_t data[4096];
} data32_canary;

static bool
ufs_data32_ready(void)
{
	return os_atomic_load(&data32_state, acquire) == DATA32_READY;
}

/* Read back the blocks just written (bounce is one page) and compare them with src. */
static int
ufs_data32_verify(uint8_t *bounce, uint64_t logical, uint64_t physical, const uint8_t *src, uint64_t len)
{
	unsigned blocks = (unsigned)(len / 4096);
	int error = 0;

	for (unsigned b = 0; b < blocks && error == 0; b++) {
		if (data32_verify == DATA32_VERIFY_EDGES && b != 0 && b != blocks - 1) continue;
		error = ufs_read_native(data32_userpart, physical + (uint64_t)b * 4096, bounce, 4096);
		if (error == 0 && memcmp(bounce, src + (uint64_t)b * 4096, 4096) != 0) {
			unsigned at = 0;
			while (at < 4096 && bounce[at] == src[(uint64_t)b * 4096 + at]) at++;
			os_atomic_add(&data32_verify_failures, 1ULL, relaxed);
			darwin_say("ufs data32: write verify FAILED: logical %#llx physical %#llx block %u/%u byte %u has %02x want %02x\n",
			    (unsigned long long)(logical + (uint64_t)b * 4096),
			    (unsigned long long)(physical + (uint64_t)b * 4096), b, blocks, at,
			    bounce[at], src[(uint64_t)b * 4096 + at]);
			error = EIO;
		}
	}
	if (error == 0) os_atomic_add(&data32_writes_checked, len, relaxed);
	return error;
}

static int
ufs_data32_transfer(bool write, uint64_t offset, uint8_t *buf, uint64_t len)
{
	uint8_t *bounce = NULL;
	int error = 0;

	if (offset > DATA32_BYTES || len > DATA32_BYTES - offset ||
	    (write && ((offset | len) % 4096))) {
		return EINVAL;
	}
	if (!ufs_native_on || ufs_closing || (write && !ufshc_can_write())) return ENXIO;
	if (len == 0) return 0;
	if (write && data32_verify != DATA32_VERIFY_OFF) {
		bounce = kalloc_data(4096, Z_WAITOK);
		if (bounce == NULL) return ENOMEM;
	}
	/* Locate the first logical extent and then walk only the pieces touched. */
	uint32_t low = 0, high = data32_count;
	while (low < high) {
		uint32_t mid = low + (high - low) / 2;
		if (data32_extents[mid].logical + data32_extents[mid].length <= offset) low = mid + 1;
		else high = mid;
	}
	for (uint32_t i = low; i < data32_count && len; i++) {
		const struct data32_extent *e = &data32_extents[i];
		if (offset < e->logical || offset >= e->logical + e->length) { error = EIO; break; }
		uint64_t within = offset - e->logical, take = MIN(e->length - within, len);
		if (write) {
			error = ufshc_write(ufs_lun[data32_userpart], ufs_lun_offset[data32_userpart] + e->physical + within, buf, take);
			if (error == 0 && bounce != NULL) {
				error = ufs_data32_verify(bounce, offset, e->physical + within, buf, take);
			}
			if (error == 0 && data32_verify != DATA32_VERIFY_OFF) {
				/* The piece's last block is the one the next flush reads back from the flash. */
				lck_mtx_lock(&data32_verify_lock);
				data32_canary.valid = true;
				data32_canary.physical = e->physical + within + take - 4096;
				memcpy(data32_canary.data, buf + take - 4096, 4096);
				lck_mtx_unlock(&data32_verify_lock);
			}
		} else {
			error = ufs_read_native(data32_userpart, e->physical + within, buf, take);
		}
		if (error) break;
		offset += take;
		buf += take;
		len -= take;
	}
	if (bounce != NULL) kfree_data(bounce, 4096);
	return error ? error : (len == 0 ? 0 : EIO);
}

static int
ufs_data32_io(bool write, uint64_t offset, uint8_t *buf, uint64_t len)
{
	return ufs_data32_ready() ? ufs_data32_transfer(write, offset, buf, len) : ENXIO;
}

static int
ufs_data32_flush(void)
{
	uint8_t *want = NULL, *got = NULL;
	uint64_t physical = 0;
	bool check = false;
	int error;

	if (!ufs_data32_ready()) return ENXIO;
	if (data32_verify != DATA32_VERIFY_OFF) {
		want = kalloc_data(4096, Z_WAITOK);
		got = kalloc_data(4096, Z_WAITOK);
		if (want == NULL || got == NULL) {
			if (want != NULL) kfree_data(want, 4096);
			if (got != NULL) kfree_data(got, 4096);
			return ENOMEM;
		}
		/* Take the canary before the flush: a write that lands after it belongs to the next flush. */
		lck_mtx_lock(&data32_verify_lock);
		if (data32_canary.valid) {
			check = true;
			physical = data32_canary.physical;
			memcpy(want, data32_canary.data, 4096);
			data32_canary.valid = false;
		}
		lck_mtx_unlock(&data32_verify_lock);
	}
	error = ufshc_flush(ufs_lun[data32_userpart]);
	if (error != 0) {
		if (check) {
			/* The flush did not complete: keep the canary for the next one. */
			lck_mtx_lock(&data32_verify_lock);
			if (!data32_canary.valid) {
				data32_canary.valid = true;
				data32_canary.physical = physical;
				memcpy(data32_canary.data, want, 4096);
			}
			lck_mtx_unlock(&data32_verify_lock);
		}
	} else if (check) {
		error = ufs_read_native(data32_userpart, physical, got, 4096);
		if (error == 0 && memcmp(want, got, 4096) != 0) {
			unsigned at = 0;
			while (at < 4096 && want[at] == got[at]) at++;
			os_atomic_add(&data32_verify_failures, 1ULL, relaxed);
			darwin_say("ufs data32: post-flush read-back FAILED: physical %#llx byte %u has %02x want %02x\n",
			    (unsigned long long)(physical + at), at, got[at], want[at]);
			error = EIO;
		} else if (error == 0) {
			os_atomic_add(&data32_flush_checks, 1, relaxed);
		}
	}
	if (want != NULL) kfree_data(want, 4096);
	if (got != NULL) kfree_data(got, 4096);
	return error;
}

static int
ufs_data32_apfs_read(__unused void *ctx, uint64_t offset, void *buf, size_t len)
{
	return ufs_data32_transfer(false, offset, buf, len);
}

static int
ufs_data32_check_apfs(const uint8_t *hash)
{
	uint8_t *block = kalloc_data(4096, Z_WAITOK), digest[SHA256_DIGEST_LENGTH];
	struct apfs_nx *nx = NULL;
	struct apfs_vol *vol = NULL;
	struct apfs_dev dev = { .size = DATA32_BYTES, .read = ufs_data32_apfs_read };
	SHA256_CTX sha;
	int error = ENOMEM;

	if (!block) return error;
	error = ufs_data32_transfer(false, 0, block, 4096);
	if (error) goto out;
	SHA256_Init(&sha);
	SHA256_Update(&sha, block, 4096);
	SHA256_Final(digest, &sha);
	if (memcmp(digest, hash, sizeof(digest)) || memcmp(block + 32, "NXSB", 4) ||
	    ufs_data_le(block + 36, 4) != 4096 || ufs_data_le(block + 40, 8) != DATA32_BYTES / 4096) {
		error = EINVAL;
		goto out;
	}
	nx = kalloc_type(struct apfs_nx, Z_WAITOK | Z_ZERO);
	vol = kalloc_type(struct apfs_vol, Z_WAITOK | Z_ZERO);
	if (!nx || !vol) { error = ENOMEM; goto out; }
	error = apfs_nx_open(nx, &dev);
	if (!error) {
		error = apfs_vol_open(nx, 0, vol);
		if (!error && (strcmp(vol->name, "Data") || nx->block_count != DATA32_BYTES / 4096)) error = EINVAL;
		apfs_nx_close(nx);
	}
out:
	if (vol) kfree_type(struct apfs_vol, vol);
	if (nx) kfree_type(struct apfs_nx, nx);
	kfree_data(block, 4096);
	return error;
}

static void
ufs_data32_worker(__unused void *arg, __unused wait_result_t wr)
{
	const uint8_t *m = data32_manifest;
	uint32_t count = (uint32_t)ufs_data_le(m + 12, 4), part = ufs_entry("userdata"), devpart = ufs_entry("darwin_var");
	uint64_t first = ufs_data_le(m + 16, 8), blocks = ufs_data_le(m + 24, 8), total = 0;
	uint32_t verify = DATA32_VERIFY_EDGES;
	struct ufshc_write_range *ranges = NULL;
	const char *why = "userdata geometry or native driver";
	int error;

	(void)PE_parse_boot_argn("ufs_verify", &verify, sizeof(verify));
	data32_verify = verify > DATA32_VERIFY_ALL ? DATA32_VERIFY_ALL : verify;

	if (!ufs_ready || !ufs_standalone_mode || !ufs_native_on || ufshc_can_write() ||
	    part >= ufs_parts || devpart >= ufs_parts || !(ufs_parts_tbl[devpart].flags & BLOCK_PART_DATA32) ||
	    ufs_lun[part] == 0xff || ufs_parts_tbl[part].block_size != 4096 ||
	    ufs_parts_tbl[part].start_lba != first || ufs_parts_tbl[part].blocks != blocks ||
	    blocks > UINT64_MAX / 4096 || first > UINT64_MAX / 4096 - blocks ||
	    ufs_data_le(m + 32, 8) != DATA32_BYTES / 4096 || !ufs_data_le(m + 40, 8)) goto fail;
	ranges = kalloc_data(count * sizeof(*ranges), Z_WAITOK);
	if (!ranges) { why = "range allocation"; goto fail; }
	why = "extent bounds or overlap";
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = m + DATA32_HEADER + i * 8;
		uint64_t at = ufs_data_le(e, 4), n = ufs_data_le(e + 4, 4);
		if (!at || !n || at > blocks || n > blocks - at || n > DATA32_BYTES / 4096 - total) goto fail;
		data32_extents[i] = (struct data32_extent){ .logical = total * 4096, .physical = at * 4096, .length = n * 4096 };
		/* Insertion-sort the physical whitelist; image order remains intact. */
		uint32_t j = i;
		while (j && ranges[j - 1].first > first + at) { ranges[j] = ranges[j - 1]; j--; }
		ranges[j] = (struct ufshc_write_range){ .first = first + at, .end = first + at + n };
		total += n;
	}
	if (total != DATA32_BYTES / 4096) goto fail;
	for (uint32_t i = 1; i < count; i++) if (ranges[i - 1].end > ranges[i].first) goto fail;
	data32_userpart = part;
	data32_count = count;
	why = "APFS identity or container check";
	if (ufs_data32_check_apfs(m + 64) != 0) goto fail;
	lck_mtx_lock(&data32_lock);
	if (os_atomic_load(&data32_state, acquire) != DATA32_VALIDATING) {
		lck_mtx_unlock(&data32_lock);
		why = "expired lease";
		goto fail;
	}
	why = "UFS write-window validation";
	error = ufshc_install_data_windows(ufs_lun[part], ranges, count);
	if (error) { lck_mtx_unlock(&data32_lock); goto fail; }
	void *block = devfs_make_node(makedev(ufs_bmajor, devpart), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "ufs_darwin_var");
	void *raw = devfs_make_node(makedev(ufs_cmajor, devpart), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "rufs_darwin_var");
	if (!block || !raw) {
		if (block) devfs_remove(block);
		if (raw) devfs_remove(raw);
		ufshc_revoke_data_windows();
		lck_mtx_unlock(&data32_lock);
		why = "device publication";
		goto fail;
	}
	ufs_parts_tbl[devpart].block_rw = true;
	os_atomic_store(&data32_state, DATA32_READY, release);
	lck_mtx_unlock(&data32_lock);
	kfree_data(ranges, count * sizeof(*ranges));
	darwin_say("ufs data32: verified 32 GiB APFS Data, %u extents, published /dev/ufs_darwin_var read-write (write verify %s)\n",
	    count, data32_verify == DATA32_VERIFY_ALL ? "every block" : data32_verify == DATA32_VERIFY_EDGES ? "first+last block" : "off");
	return;
fail:
	if (ranges) kfree_data(ranges, count * sizeof(*ranges));
	os_atomic_store(&data32_state, DATA32_FAILED, release);
	darwin_say("ufs data32: REFUSED (%s), RAM data fallback\n", why);
}

/* The existing physical USB log channel carries the live manifest as a
 * bounded stream. The image contains only its SHA-256 commitment. */
bool
darwin_ufs_data32_feed(const uint8_t *data, uint32_t len)
{
	char expected[65] = {0}, actual[65];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	SHA256_CTX sha;
	thread_t thread;
	uint32_t root_rw = 0, write = 0;

	if (!PE_parse_boot_arg_str("ufs_data32", expected, sizeof(expected)) || strlen(expected) != 64) return false;
	PE_parse_boot_argn("root_rw", &root_rw, sizeof(root_rw));
	PE_parse_boot_argn("ufs_write", &write, sizeof(write));
	if (root_rw || write) return false;
	lck_mtx_lock(&data32_lock);
	if (os_atomic_load(&data32_state, acquire) != DATA32_WAITING) { lck_mtx_unlock(&data32_lock); return true; }
	if (data32_received == 0 && memcmp(data, "HKDATA32", MIN(len, 8)) != 0) {
		lck_mtx_unlock(&data32_lock);
		return false;
	}
	if (!len || len > DATA32_MAX - data32_received) goto reject;
	memcpy(data32_manifest + data32_received, data, len);
	data32_received += len;
	if (memcmp(data32_manifest, "HKDATA32", MIN(data32_received, 8))) goto reject;
	if (data32_received < 16) { lck_mtx_unlock(&data32_lock); return true; }
	uint32_t total = (uint32_t)ufs_data_le(data32_manifest + 8, 4), count = (uint32_t)ufs_data_le(data32_manifest + 12, 4);
	if (!count || count > UFSHC_DATA_MAX_WINDOWS || total != DATA32_HEADER + count * 8 || data32_received > total) goto reject;
	if (data32_received < total) { lck_mtx_unlock(&data32_lock); return true; }
	SHA256_Init(&sha);
	SHA256_Update(&sha, data32_manifest, total);
	SHA256_Final(digest, &sha);
	for (unsigned i = 0; i < sizeof(digest); i++) snprintf(actual + i * 2, 3, "%02x", digest[i]);
	if (memcmp(expected, actual, 64)) goto reject;
	os_atomic_store(&data32_state, DATA32_VALIDATING, release);
	lck_mtx_unlock(&data32_lock);
	if (kernel_thread_start(ufs_data32_worker, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
	else os_atomic_store(&data32_state, DATA32_FAILED, release);
	return true;
reject:
	os_atomic_store(&data32_state, DATA32_FAILED, release);
	lck_mtx_unlock(&data32_lock);
	darwin_say("ufs data32: REFUSED (manifest framing or commitment)\n");
	return true;
}

/* Called before early userspace. A late or missing host cannot arm writes
 * after /private/var has already fallen back to RAM. */
void
darwin_ufs_data32_wait(void)
{
	char commitment[65] = {0};
	if (!PE_parse_boot_arg_str("ufs_data32", commitment, sizeof(commitment)) || strlen(commitment) != 64) return;
	darwin_say("ufs data32: awaiting live extent lease\n");
	for (unsigned i = 0; i < 250; i++) {
		uint32_t state = os_atomic_load(&data32_state, acquire);
		if (state == DATA32_READY || state == DATA32_FAILED) return;
		IOSleep(100);
	}
	lck_mtx_lock(&data32_lock);
	if (!ufs_data32_ready()) {
		os_atomic_store(&data32_state, DATA32_FAILED, release);
		darwin_say("ufs data32: lease deadline expired, RAM data fallback\n");
	}
	lck_mtx_unlock(&data32_lock);
}
