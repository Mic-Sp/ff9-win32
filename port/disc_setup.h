/* Zero-dependency First-Run 4-Disc Setup helper (--setup <dir>).
 * Scans a user directory for raw 2352-byte/sector NTSC-U FF9 images (.bin/.img),
 * validates ISO9660 PVD, auto-identifies Discs 1-4 (SLUS_012.51/.95/.96/.97),
 * verifies Disc 1 SLUS_012.51 SHA-1, and hardlinks or copies them into
 * <data_dir>/raw/FF9 CD1.img .. FF9 CD4.img. */
#ifndef WIN32_DISC_SETUP_H
#define WIN32_DISC_SETUP_H

enum DiscSetupStatus {
    DISC_SETUP_MESSAGE,
    DISC_SETUP_FOUND,
    DISC_SETUP_MISSING,
    DISC_SETUP_INVALID,
    DISC_SETUP_INSTALLING,
    DISC_SETUP_READY
};

#ifdef __cplusplus
extern "C" {
#endif

int disc_setup_run(const char *src_dir, const char *data_dir);

/* Runs synchronously, calling back on the calling thread. Disc is 1..4, or
 * 0 for an overall message. Percent is meaningful while installing.
 * Message is valid for the duration of the callback. */
typedef void (*DiscSetupProgress)(void *user, int disc, enum DiscSetupStatus status,
                                  int percent, const char *message);
int disc_setup_run_with_progress(const char *src_dir, const char *data_dir,
                                 DiscSetupProgress progress, void *user);

#ifdef __cplusplus
}
#endif

#endif
