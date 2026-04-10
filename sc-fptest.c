/* sc-fptest — libfprint direct verify (no fprintd, no PAM)
 *
 * Usage:
 *   ./sc-fptest enroll          — enroll finger, save to ~/.sc-fprint/
 *   ./sc-fptest verify          — verify finger against saved print
 *   ./sc-fptest info            — show device info and features
 *
 * Build: make
 * Needs: USB device access (root or udev rule)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fprint.h>

#define PRINT_DIR  ".sc-fprint"
#define PRINT_FILE ".sc-fprint/finger.dat"

static FpContext *ctx = NULL;
static FpDevice  *dev = NULL;

static void
match_cb(FpDevice *device G_GNUC_UNUSED, FpPrint *match, FpPrint *print G_GNUC_UNUSED,
         gpointer user_data G_GNUC_UNUSED, GError *error)
{
    if (error) {
        fprintf(stderr, "  Retry: %s\n", error->message);
        return;
    }
    printf("  >> %s\n", match ? "MATCH" : "NO MATCH");
}

static void
enroll_cb(FpDevice *device, gint completed_stages,
          FpPrint *print G_GNUC_UNUSED, gpointer user_data G_GNUC_UNUSED,
          GError *error)
{
    if (error) {
        fprintf(stderr, "  Stage error: %s\n", error->message);
        return;
    }
    printf("  Stage %d/%d complete\n", completed_stages,
           fp_device_get_nr_enroll_stages(device));
}

static gboolean
init_device(void)
{
    g_autoptr(GError) error = NULL;
    GPtrArray *devices;

    ctx = fp_context_new();
    fp_context_enumerate(ctx);
    devices = fp_context_get_devices(ctx);

    if (devices->len == 0) {
        fprintf(stderr, "No fingerprint devices found.\n");
        return FALSE;
    }

    dev = g_ptr_array_index(devices, 0);

    if (!fp_device_open_sync(dev, NULL, &error)) {
        fprintf(stderr, "Open failed: %s\n", error->message);
        return FALSE;
    }

    return TRUE;
}

static void
cleanup(void)
{
    if (dev && fp_device_is_open(dev))
        fp_device_close_sync(dev, NULL, NULL);
    g_clear_object(&ctx);
}

static char *
get_print_path(void)
{
    return g_build_filename(g_get_home_dir(), PRINT_FILE, NULL);
}

static gboolean
save_print(FpPrint *print)
{
    g_autoptr(GError) error = NULL;
    guchar *data = NULL;
    gsize length = 0;
    g_autofree char *dir = g_build_filename(g_get_home_dir(), PRINT_DIR, NULL);
    g_autofree char *path = get_print_path();

    if (!fp_print_serialize(print, &data, &length, &error)) {
        fprintf(stderr, "Serialize failed: %s\n", error->message);
        return FALSE;
    }

    g_mkdir_with_parents(dir, 0700);

    if (!g_file_set_contents(path, (const char *)data, length, &error)) {
        fprintf(stderr, "Save failed: %s\n", error->message);
        g_free(data);
        return FALSE;
    }

    g_free(data);
    printf("Saved print to %s (%zu bytes)\n", path, length);
    return TRUE;
}

static FpPrint *
load_print(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *path = get_print_path();
    guchar *data = NULL;
    gsize length = 0;

    if (!g_file_get_contents(path, (char **)&data, &length, &error)) {
        fprintf(stderr, "Load failed: %s\n", error->message);
        return NULL;
    }

    FpPrint *print = fp_print_deserialize(data, length, &error);
    g_free(data);

    if (!print) {
        fprintf(stderr, "Deserialize failed: %s\n", error->message);
        return NULL;
    }

    printf("Loaded print from %s\n", path);
    return print;
}

static int
do_info(void)
{
    if (!init_device()) return 1;

    FpDeviceFeature feat = fp_device_get_features(dev);

    printf("Device: %s (%s)\n", fp_device_get_name(dev), fp_device_get_driver(dev));
    printf("Features: 0x%x\n", feat);
    printf("  CAPTURE:          %s\n", (feat & FP_DEVICE_FEATURE_CAPTURE) ? "yes" : "no");
    printf("  IDENTIFY:         %s\n", (feat & FP_DEVICE_FEATURE_IDENTIFY) ? "yes" : "no");
    printf("  VERIFY:           %s\n", (feat & FP_DEVICE_FEATURE_VERIFY) ? "yes" : "no");
    printf("  STORAGE:          %s\n", (feat & FP_DEVICE_FEATURE_STORAGE) ? "yes" : "no");
    printf("  STORAGE_LIST:     %s\n", (feat & FP_DEVICE_FEATURE_STORAGE_LIST) ? "yes" : "no");
    printf("  STORAGE_DELETE:   %s\n", (feat & FP_DEVICE_FEATURE_STORAGE_DELETE) ? "yes" : "no");
    printf("  STORAGE_CLEAR:    %s\n", (feat & FP_DEVICE_FEATURE_STORAGE_CLEAR) ? "yes" : "no");
    printf("  DUPLICATES_CHECK: %s\n", (feat & FP_DEVICE_FEATURE_DUPLICATES_CHECK) ? "yes" : "no");
    printf("  ALWAYS_ON:        %s\n", (feat & FP_DEVICE_FEATURE_ALWAYS_ON) ? "yes" : "no");
    printf("  UPDATE_PRINT:     %s\n", (feat & FP_DEVICE_FEATURE_UPDATE_PRINT) ? "yes" : "no");
    printf("Enroll stages: %d\n", fp_device_get_nr_enroll_stages(dev));
    printf("Scan type: %d\n", fp_device_get_scan_type(dev));

    cleanup();
    return 0;
}

static int
do_enroll(void)
{
    g_autoptr(GError) error = NULL;
    if (!init_device()) return 1;

    int stages = fp_device_get_nr_enroll_stages(dev);
    printf("Enrolling right index finger (%d stages)...\n", stages);
    printf("Place and lift your finger repeatedly.\n");

    FpPrint *template = fp_print_new(dev);
    g_object_ref_sink(template);
    fp_print_set_finger(template, FP_FINGER_RIGHT_INDEX);
    fp_print_set_username(template, g_get_user_name());

    FpPrint *print = fp_device_enroll_sync(dev, template, NULL,
                                           enroll_cb, NULL, &error);
    g_object_unref(template);

    if (!print) {
        fprintf(stderr, "Enroll failed: %s\n", error->message);
        cleanup();
        return 1;
    }

    printf("Enrollment complete!\n");
    gboolean saved = save_print(print);
    g_object_unref(print);

    cleanup();
    return saved ? 0 : 1;
}

static int
do_verify(void)
{
    g_autoptr(GError) error = NULL;
    if (!init_device()) return 1;

    FpPrint *enrolled = load_print();
    if (!enrolled) {
        fprintf(stderr, "No enrolled print. Run: sc-fptest enroll\n");
        cleanup();
        return 1;
    }

    gboolean matched = FALSE;

    printf("Place your finger on the reader...\n");
    gboolean ok = fp_device_verify_sync(dev, enrolled, NULL,
                                        match_cb, NULL,
                                        &matched, NULL, &error);
    g_object_unref(enrolled);

    if (!ok) {
        fprintf(stderr, "Verify failed: %s\n", error->message);
        cleanup();
        return 1;
    }

    printf("Result: %s\n", matched ? "VERIFIED" : "NOT MATCHED");

    cleanup();
    return matched ? 0 : 1;
}

int main(int argc, char *argv[])
{
    if (argc < 2 || strcmp(argv[1], "info") == 0)
        return do_info();
    else if (strcmp(argv[1], "enroll") == 0)
        return do_enroll();
    else if (strcmp(argv[1], "verify") == 0)
        return do_verify();
    else {
        fprintf(stderr, "Usage: %s [info|enroll|verify]\n", argv[0]);
        return 1;
    }
}
