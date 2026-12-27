/*
 * Host ASan/UBSan unit test for 0069-x1e-ane-chipid-maxcomlen-and-desktop-exclusions.patch:
 * verifies MAXCOMLEN (16-char) truncated p_comm matching and desktop exclusion patterns.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifndef X1E_TEST_MAXCOMLEN
#define X1E_TEST_MAXCOMLEN 16
#endif

static const char *
test_strnstr(const char *hay, const char *needle, size_t len)
{
	size_t nlen = strlen(needle);
	if (nlen == 0) {
		return hay;
	}
	for (size_t i = 0; i < len && hay[i] != '\0'; i++) {
		if (i + nlen <= len && strncmp(hay + i, needle, nlen) == 0) {
			return hay + i;
		}
	}
	return NULL;
}

static bool
x1e_ane_proc_excluded(const char *full_proc_name)
{
	static const char * const desktopCoreProcs[] = {
		"WindowServer",
		"Dock",
		"loginwindow",
		"Finder",
		"SystemUIServer",
		"ControlCenter",
		"WallpaperAgent",
		"NotificationCenter",
		"chronod",
		"Spotlight",
		"universalaccessd",
		"CoreServicesUIAgent",
		"OSDUIHelper",
		"talagent",
	};

	/* Simulate XNU proc_selfname() truncation to MAXCOMLEN (16) bytes + NUL. */
	char comm[X1E_TEST_MAXCOMLEN + 1];
	memset(comm, 0, sizeof(comm));
	strncpy(comm, full_proc_name, X1E_TEST_MAXCOMLEN);

	if (strncmp(comm, "Wallpaper", 9) == 0 ||
	    strncmp(comm, "Neptune", 7) == 0 ||
	    strncmp(comm, "ScreenSaver", 11) == 0 ||
	    test_strnstr(comm, "Widg", sizeof(comm)) != NULL ||
	    test_strnstr(comm, "ScreenSaver", sizeof(comm)) != NULL) {
		return true;
	}
	for (size_t i = 0; i < sizeof(desktopCoreProcs) / sizeof(desktopCoreProcs[0]); ++i) {
		if (strncmp(comm, desktopCoreProcs[i], X1E_TEST_MAXCOMLEN) == 0) {
			return true;
		}
	}
	return false;
}

int
main(void)
{
	/* Critical bug fix: >=16-char names truncated by p_comm MUST now match */
	assert(x1e_ane_proc_excluded("CoreServicesUIAgent"));
	assert(x1e_ane_proc_excluded("NotificationCenter"));
	assert(x1e_ane_proc_excluded("universalaccessd"));

	/* Core desktop & newly added daemons */
	assert(x1e_ane_proc_excluded("WindowServer"));
	assert(x1e_ane_proc_excluded("Dock"));
	assert(x1e_ane_proc_excluded("loginwindow"));
	assert(x1e_ane_proc_excluded("Finder"));
	assert(x1e_ane_proc_excluded("chronod"));
	assert(x1e_ane_proc_excluded("Spotlight"));
	assert(x1e_ane_proc_excluded("OSDUIHelper"));
	assert(x1e_ane_proc_excluded("talagent"));

	/* Prefix & substring exclusions */
	assert(x1e_ane_proc_excluded("WallpaperVideoExtension"));
	assert(x1e_ane_proc_excluded("NeptuneOneExtension"));
	assert(x1e_ane_proc_excluded("ScreenSaverEngine"));
	assert(x1e_ane_proc_excluded("WeatherWidget"));
	assert(x1e_ane_proc_excluded("MyScreenSaver"));

	/* ANE / CoreML / Vision user processes MUST NOT be excluded */
	assert(!x1e_ane_proc_excluded("mediaanalysisd"));
	assert(!x1e_ane_proc_excluded("photoanalysisd"));
	assert(!x1e_ane_proc_excluded("python3"));
	assert(!x1e_ane_proc_excluded("x1e-aned"));
	assert(!x1e_ane_proc_excluded("Google Chrome Helper"));
	assert(!x1e_ane_proc_excluded("WeChat"));

	printf("test_ane_exclusion: all assertions passed\n");
	return 0;
}
