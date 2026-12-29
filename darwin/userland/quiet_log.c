/*
 * libdarwin-quiet.dylib: redirect stdout/stderr of noisy daemons (bluetoothd crash-loop,
 * CoreData recovery chatter) to /dev/null so /dev/console stays readable for diagnostics.
 * Inserted by name: QUIET_LOG="NAME ..." darwin/userland/root26-darwin.sh.
 */
#include <fcntl.h>
#include <unistd.h>

__attribute__((constructor)) static void
stdio_to_null(void)
{
	int fd = open("/dev/null", O_WRONLY | O_NOCTTY);

	if (fd >= 0) {
		if (fd != 1) {
			dup2(fd, 1);
		}
		if (fd != 2) {
			dup2(fd, 2);
		}
		if (fd > 2) {
			close(fd);
		}
	}
}
