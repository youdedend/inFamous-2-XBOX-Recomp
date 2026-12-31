#include <stdio.h>
#include <string.h>

#include "../uwp_vfs_paths.h"

static int failures = 0;

static void check_map(const char* name, const If2UwpVfsRoots* roots,
                      const char* guest, const char* expected)
{
    char out[2048];
    int rc = if2_uwp_vfs_map(roots, guest, out, sizeof out);
    if (rc != 0 || strcmp(out, expected) != 0) {
        fprintf(stderr, "FAIL %s: rc=%d path=%s expected=%s\n", name, rc,
                rc == 0 ? out : "<none>", expected);
        ++failures;
    }
}

static void check_reject(const char* name, const If2UwpVfsRoots* roots,
                         const char* guest)
{
    char out[2048];
    if (if2_uwp_vfs_map(roots, guest, out, sizeof out) == 0) {
        fprintf(stderr, "FAIL %s: unexpectedly mapped to %s\n", name, out);
        ++failures;
    }
}

static void check_normalize(const char* name, const char* guest, int expected)
{
    char out[1024];
    int rc = if2_uwp_normalize_guest(guest, out, sizeof out);
    if ((rc == 0) != expected) {
        fprintf(stderr, "FAIL %s: normalize rc=%d out=%s\n", name, rc, out);
        ++failures;
    } else if (expected && strcmp(out, "/PS3_GAME/USRDIR/EBOOT.elf") != 0) {
        fprintf(stderr, "FAIL %s: normalize out=%s\n", name, out);
        ++failures;
    }
}

int main(void)
{
    If2UwpVfsRoots roots = {0};
    char out[2048];

    roots.disc = "E:/game/disc";
    roots.hdd0 = "D:/durable/hdd0";
    roots.hdd1 = "D:/durable/hdd1";
    roots.local_state = "C:/Users/Test/AppData/Local/Package/LocalState";

    check_map("disc", &roots, "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf",
              "E:/game/disc/PS3_GAME/USRDIR/EBOOT.elf");
    check_map("app_home", &roots, "/app_home/PS3_GAME/USRDIR/EBOOT.elf",
              "E:/game/disc/PS3_GAME/USRDIR/EBOOT.elf");
    check_map("loose disc", &roots, "/PS3_GAME/ICON0.PNG", "E:/game/disc/PS3_GAME/ICON0.PNG");
    check_map("hdd0", &roots, "/dev_hdd0/game/BCUS98125/patch/psarc/patch4.psarc",
              "D:/durable/hdd0/game/BCUS98125/patch/psarc/patch4.psarc");
    check_map("hdd1", &roots, "/dev_hdd1/cache/shader/entry.bin",
              "D:/durable/hdd1/cache/shader/entry.bin");
    check_map("hdd0 fallback", &(If2UwpVfsRoots){roots.disc, NULL, NULL, roots.local_state, NULL, NULL},
              "/dev_hdd0/game/BCUS98125/USRDIR/EBOOT.elf",
              "C:/Users/Test/AppData/Local/Package/LocalState/hdd0/game/BCUS98125/USRDIR/EBOOT.elf");

    /* Firmware and removable USB are separate explicit roots.  Missing roots
     * reject rather than borrowing files from the game disc. */
    check_reject("firmware without root", &roots, "/dev_flash/vsh/module");
    check_reject("usb without root", &roots, "/dev_usb000/PS3_GAME/PARAM.SFO");
    check_map("firmware", &(If2UwpVfsRoots){roots.disc, roots.hdd0, roots.hdd1,
              roots.local_state, "F:/firmware", NULL},
              "/dev_flash/sys/external/flashMP3.pic",
              "F:/firmware/sys/external/flashMP3.pic");
    check_map("usb", &(If2UwpVfsRoots){roots.disc, roots.hdd0, roots.hdd1,
              roots.local_state, NULL, "E:/usb-device"},
              "/dev_usb000/PS3_GAME/PARAM.SFO", "E:/usb-device/PS3_GAME/PARAM.SFO");

    {
        If2UwpVfsRoots relative = roots;
        relative.disc = "relative/disc";
        check_reject("relative disc root", &relative, "/dev_bdvd/PS3_GAME/PARAM.SFO");
        relative = roots;
        relative.hdd0 = "relative/hdd0";
        check_reject("relative hdd0 root", &relative, "/dev_hdd0/game/BCUS98125/PARAM.SFO");
        relative = roots;
        relative.flash = "relative/flash";
        check_reject("relative firmware root", &relative, "/dev_flash/vsh/module");
        relative = roots;
        relative.usb = "C:usb-relative";
        check_reject("drive-relative usb root", &relative, "/dev_usb000/PARAM.SFO");
    }

    check_reject("parent traversal", &roots, "/dev_bdvd/../outside");
    check_reject("relative", &roots, "dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf");
    check_reject("drive", &roots, "/dev_bdvd/C:/outside");
    check_reject("unknown device", &roots, "/dev_unknown/file");
    check_reject("near device name", &roots, "/dev_hdd0x/game/file");

    if (if2_uwp_join_root("C:/base", "../outside", out, sizeof out) == 0 ||
        if2_uwp_join_root("C:/base", "safe/../../outside", out, sizeof out) == 0) {
        fprintf(stderr, "FAIL root join accepted parent traversal\n");
        ++failures;
    }

    check_normalize("absolute", "/PS3_GAME//USRDIR/./EBOOT.elf", 1);
    check_normalize("parent", "/PS3_GAME/../outside", 0);
    check_normalize("relative", "PS3_GAME/USRDIR/EBOOT.elf", 0);

    if (if2_uwp_disc_guest_path("/dev_bdvd/PS3_GAME/USRDIR/EBOOT.elf", out, sizeof out) != 0 ||
        strcmp(out, "PS3_GAME/USRDIR/EBOOT.elf") != 0) {
        fprintf(stderr, "FAIL disc guest path: %s\n", out);
        ++failures;
    }
    if (if2_uwp_local_game_path(roots.local_state, 0, out, sizeof out) != 0 ||
        strcmp(out, "C:/Users/Test/AppData/Local/Package/LocalState/hdd0/game/BCUS98125") != 0) {
        fprintf(stderr, "FAIL update path: %s\n", out);
        ++failures;
    }
    if (if2_uwp_local_game_path(roots.local_state, 1, out, sizeof out) != 0 ||
        strcmp(out, "C:/Users/Test/AppData/Local/Package/LocalState/hdd0/game/BCUS98125_INSTALL") != 0) {
        fprintf(stderr, "FAIL install path: %s\n", out);
        ++failures;
    }

    if (failures) {
        fprintf(stderr, "uwp_vfs_paths: %d failure(s)\n", failures);
        return 1;
    }
    puts("uwp_vfs_paths: PASS (normalization, roots, traversal, update/install paths)");
    return 0;
}
