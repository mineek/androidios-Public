// Installs a system image (a GSI) that did not come with the app, on the device: takes the files out
// of it and its APEXes, puts in what an iPhone needs in place of the image's own, and changes what
// cannot work here. The Java code is compiled at the first start (image/overlay/vendor/etc/ios/dexopt.sh),
// machine code when it is first used (runtime/native/late.c).
#ifndef GSI_H
#define GSI_H
#include <stdbool.h>

// image: .img, sparse or not, or a .7z, .zip, .xz or .gz with one. parts: an unpacked system image of
// the app, of which gsi_is_part() is needed. out: directory to create. tmp: for files that are only
// needed meanwhile, up to the size of the image. progress gets 0...1.
bool gsi_install(const char *image, const char *parts, const char *out, const char *tmp, void (*progress)(double), char *error, unsigned error_size);
bool gsi_is_part(const char *path);         // path: as in the app's archive, "data/..."
// Puts newer parts of the app in a system that was installed so.
bool gsi_update(const char *root, const char *parts, char *error, unsigned error_size);
// Changes the files of a system for this machine; the last step of the above, and all that the
// image in the app needs (image/build.sh).
bool gsi_fit(const char *root, char *error, unsigned error_size);
// Removes all data and apps: /data is as in a new image.
bool gsi_wipe(const char *root, char *error, unsigned error_size);
// Magisk, which is among the app's parts: starts with Android, or no longer.
bool gsi_root(const char *root, bool on, char *error, unsigned error_size);
bool gsi_is_rooted(const char *root);
#endif
