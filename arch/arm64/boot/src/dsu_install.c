/* Part of the loader (included by loader.c, not compiled alone): the install of the DSU image into userdata ("oem install"). */
/*
 * "oem install meta"        the next download is the lp_metadata block, written at the start of the metadata
 *                           partition (one download, then the install ends)
 * "oem install data HEX"    the downloads that follow are the system image, in order, written from the start of
 *                           userdata: HEX is the image's size in bytes (whole blocks). Ends with "oem install end"
 * "oem install end"         stops the install; reports how much was written
 *
 * Only the partitions named "userdata" and "metadata" can be reached, and only through UEFI's own transfer list
 * (the same rule as "oem dsu patch"). Every write is read back and compared before the reply is OKAY.
 */
#define INSTALL_NONE  0
#define INSTALL_META  1
#define INSTALL_DATA  2
#define INSTALL_META_MAX (1u << 20)

static int install_mode;
static efi_block_io *install_target;
static uint64_t install_pos, install_total;

static int
install_write(const uint8_t *src, uint64_t n)
{
	uint64_t bs = install_target->media->block_size, at;

	if (bs == 0 || install_pos % bs || n % bs || n == 0) {
		fb_reply("FAIL", "install: download not whole blocks");
		return 0;
	}
	if (install_mode == INSTALL_DATA && (install_pos > install_total || n > install_total - install_pos)) {
		fb_reply("FAIL", "install: more than the size given");
		return 0;
	}
	if (install_mode == INSTALL_META && (install_pos != 0 || n > INSTALL_META_MAX)) {
		fb_reply("FAIL", "install: the metadata block is at most 1 MB");
		return 0;
	}
	if (!hc_list_is_uefis()) {
		fb_reply("FAIL", "install: the storage is not UEFI's now (see oem log)");
		return 0;
	}
	at = install_pos / bs;
	if (EFI_ERROR(install_target->write_blocks(install_target, install_target->media->media_id, at, n, (void *)src)) ||
	    EFI_ERROR(install_target->flush_blocks(install_target))) {
		fb_reply("FAIL", "install: write failed");
		return 0;
	}
	for (uint64_t done = 0; done < n;) {
		uint64_t piece = n - done > sizeof(dsu_check) ? sizeof(dsu_check) : n - done;

		if (EFI_ERROR(install_target->read_blocks(install_target, install_target->media->media_id, at + done / bs,
		    piece, dsu_check)) || memcmp(dsu_check, src + done, piece) != 0) {
			print("install: %d bytes at block %x did not read back\n", piece, at + done / bs);
			fb_reply("FAIL", "install: read back differs");
			return 0;
		}
		done += piece;
	}
	install_pos += n;
	return 1;
}

static void
install_command(const char *cmd)
{
	if (starts_with(cmd, "oem install meta")) {
		install_target = partition_named("metadata");
		if (install_target == NULL) {
			fb_reply("FAIL", "install: no metadata partition");
			return;
		}
		install_mode = INSTALL_META;
		install_pos = 0;
		fb_reply("OKAY", "");
		return;
	}
	if (starts_with(cmd, "oem install data ")) {
		const char *c = cmd + 17;
		uint64_t size = 0;

		if (!number_given(&c, 16, &size) || *c != 0 || size == 0) {
			fb_reply("FAIL", "install: oem install data SIZE, in hex");
			return;
		}
		install_target = partition_named("userdata");
		if (install_target == NULL || install_target->media->block_size == 0 ||
		    size % install_target->media->block_size != 0 ||
		    size > (install_target->media->last_block + 1) * install_target->media->block_size) {
			fb_reply("FAIL", "install: no userdata partition, or the size does not fit it");
			return;
		}
		install_mode = INSTALL_DATA;
		install_total = size;
		install_pos = 0;
		fb_reply("OKAY", "");
		return;
	}
	if (starts_with(cmd, "oem install end")) {
		print("install: ended: %x bytes written of %x\n", install_pos, install_total);
		install_mode = INSTALL_NONE;
		install_target = NULL;
		fb_reply("OKAY", "");
		return;
	}
	fb_reply("FAIL", "install: meta | data SIZE | end");
}
