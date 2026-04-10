/* sc-fprintd — fingerprint verify daemon over Unix socket
 *
 * Keeps libfprint device open, accepts verify requests from clients.
 * Protocol (text, newline-delimited):
 *   Client → "VERIFY\n"    — start fingerprint verification
 *   Client → "CANCEL\n"    — abort current verify
 *   Server → "READY\n"     — device ready, waiting for finger
 *   Server → "MATCH\n"     — fingerprint matched
 *   Server → "NO_MATCH\n"  — fingerprint didn't match
 *   Server → "ERROR:msg\n" — error occurred
 *
 * Socket: $XDG_RUNTIME_DIR/sc-fprintd.sock
 * Build:  make sc-fprintd
 */

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <fprint.h>

#define PRINT_DIR  ".sc-fprint"
#define PRINT_FILE ".sc-fprint/finger.dat"

typedef enum {
    STATE_IDLE,
    STATE_VERIFYING,
} DaemonState;

static GMainLoop   *loop       = NULL;
static FpContext    *ctx        = NULL;
static FpDevice    *dev        = NULL;
static GCancellable *cancel    = NULL;
static int          listen_fd  = -1;
static int          client_fd  = -1;
static guint        client_watch_id = 0;
static DaemonState  state      = STATE_IDLE;
static char        *sock_path  = NULL;

/* ── helpers ───────────────────────────────────────────────────── */

static void
client_send(const char *msg)
{
    if (client_fd < 0)
        return;
    /* best-effort write */
    (void)write(client_fd, msg, strlen(msg));
}

static void
client_close(void)
{
    if (client_watch_id) {
        g_source_remove(client_watch_id);
        client_watch_id = 0;
    }
    if (client_fd >= 0) {
        close(client_fd);
        client_fd = -1;
    }
    state = STATE_IDLE;
}

static char *
get_print_path(void)
{
    return g_build_filename(g_get_home_dir(), PRINT_FILE, NULL);
}

static FpPrint *
load_print(void)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *path = get_print_path();
    guchar *data = NULL;
    gsize length = 0;

    if (!g_file_get_contents(path, (char **)&data, &length, &error)) {
        fprintf(stderr, "load_print: %s\n", error->message);
        return NULL;
    }

    FpPrint *print = fp_print_deserialize(data, length, &error);
    g_free(data);

    if (!print) {
        fprintf(stderr, "deserialize: %s\n", error->message);
        return NULL;
    }

    return print;
}

/* ── fingerprint callbacks ─────────────────────────────────────── */

static void
match_cb(FpDevice *device G_GNUC_UNUSED,
         FpPrint  *match,
         FpPrint  *print G_GNUC_UNUSED,
         gpointer  user_data G_GNUC_UNUSED,
         GError   *error)
{
    if (error) {
        fprintf(stderr, "match_cb retry: %s\n", error->message);
        return;
    }
    printf("match_cb: %s\n", match ? "MATCH" : "NO MATCH");
}

static void
verify_done_cb(GObject      *source,
               GAsyncResult *result,
               gpointer      user_data G_GNUC_UNUSED)
{
    g_autoptr(GError) error = NULL;
    gboolean matched = FALSE;

    gboolean ok = fp_device_verify_finish(FP_DEVICE(source), result,
                                          &matched, NULL, &error);

    if (!ok) {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            printf("verify: cancelled\n");
            client_send("ERROR:cancelled\n");
        } else {
            fprintf(stderr, "verify error: %s\n", error->message);
            char buf[256];
            snprintf(buf, sizeof(buf), "ERROR:%s\n", error->message);
            client_send(buf);
        }
    } else if (matched) {
        printf("verify: MATCH\n");
        client_send("MATCH\n");
    } else {
        printf("verify: NO_MATCH\n");
        client_send("NO_MATCH\n");
    }

    client_close();
}

static void
start_verify(void)
{
    FpPrint *enrolled = load_print();
    if (!enrolled) {
        client_send("ERROR:no enrolled print\n");
        client_close();
        return;
    }

    state = STATE_VERIFYING;

    g_clear_object(&cancel);
    cancel = g_cancellable_new();

    client_send("READY\n");

    fp_device_verify(dev, enrolled,
                     cancel,
                     match_cb, NULL, NULL,
                     verify_done_cb, NULL);

    g_object_unref(enrolled);
}

/* ── client I/O ────────────────────────────────────────────────── */

static gboolean
client_data_cb(GIOChannel  *chan G_GNUC_UNUSED,
               GIOCondition cond,
               gpointer     user_data G_GNUC_UNUSED)
{
    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
        printf("client disconnected\n");
        if (state == STATE_VERIFYING && cancel)
            g_cancellable_cancel(cancel);
        client_close();
        return FALSE;
    }

    char buf[64];
    ssize_t n = read(client_fd, buf, sizeof(buf) - 1);
    if (n <= 0) {
        if (state == STATE_VERIFYING && cancel)
            g_cancellable_cancel(cancel);
        client_close();
        return FALSE;
    }
    buf[n] = '\0';

    /* strip trailing newline */
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';

    if (strcmp(buf, "VERIFY") == 0) {
        if (state == STATE_VERIFYING) {
            client_send("ERROR:already verifying\n");
        } else {
            start_verify();
        }
    } else if (strcmp(buf, "CANCEL") == 0) {
        if (state == STATE_VERIFYING && cancel) {
            g_cancellable_cancel(cancel);
        }
    } else {
        char err[128];
        snprintf(err, sizeof(err), "ERROR:unknown command '%s'\n", buf);
        client_send(err);
    }

    return TRUE;
}

/* ── accept new client ─────────────────────────────────────────── */

static gboolean
accept_cb(GIOChannel  *chan G_GNUC_UNUSED,
          GIOCondition cond,
          gpointer     user_data G_GNUC_UNUSED)
{
    if (cond & (G_IO_HUP | G_IO_ERR | G_IO_NVAL))
        return FALSE;

    int fd = accept(listen_fd, NULL, NULL);
    if (fd < 0) {
        perror("accept");
        return TRUE;
    }

    /* one client at a time */
    if (client_fd >= 0) {
        const char *msg = "ERROR:busy\n";
        (void)write(fd, msg, strlen(msg));
        close(fd);
        return TRUE;
    }

    printf("client connected\n");
    client_fd = fd;

    GIOChannel *cchan = g_io_channel_unix_new(fd);
    g_io_channel_set_encoding(cchan, NULL, NULL);
    g_io_channel_set_buffered(cchan, FALSE);

    client_watch_id = g_io_add_watch(cchan,
                                     G_IO_IN | G_IO_HUP | G_IO_ERR,
                                     client_data_cb, NULL);
    g_io_channel_unref(cchan);

    return TRUE;
}

/* ── device init ───────────────────────────────────────────────── */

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

    printf("Device: %s (%s)\n", fp_device_get_name(dev),
           fp_device_get_driver(dev));
    return TRUE;
}

/* ── socket setup ──────────────────────────────────────────────── */

static gboolean
setup_socket(void)
{
    struct sockaddr_un addr;

    const char *xdg = g_get_user_runtime_dir();
    if (xdg) {
        sock_path = g_build_filename(xdg, "sc-fprintd.sock", NULL);
    } else {
        sock_path = g_strdup_printf("/tmp/sc-fprintd-%d.sock", getuid());
    }

    /* remove stale socket */
    unlink(sock_path);

    listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return FALSE;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(listen_fd);
        return FALSE;
    }

    /* owner-only access */
    chmod(sock_path, 0600);

    if (listen(listen_fd, 1) < 0) {
        perror("listen");
        close(listen_fd);
        return FALSE;
    }

    GIOChannel *chan = g_io_channel_unix_new(listen_fd);
    g_io_channel_set_encoding(chan, NULL, NULL);
    g_io_add_watch(chan, G_IO_IN | G_IO_HUP | G_IO_ERR, accept_cb, NULL);
    g_io_channel_unref(chan);

    printf("Listening on %s\n", sock_path);
    return TRUE;
}

/* ── cleanup / signal ──────────────────────────────────────────── */

static void
cleanup(void)
{
    client_close();
    g_clear_object(&cancel);

    if (dev && fp_device_is_open(dev))
        fp_device_close_sync(dev, NULL, NULL);
    g_clear_object(&ctx);

    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }

    if (sock_path) {
        unlink(sock_path);
        g_free(sock_path);
        sock_path = NULL;
    }
}

static void
signal_handler(int sig)
{
    (void)sig;
    if (loop)
        g_main_loop_quit(loop);
}

/* ── main ──────────────────────────────────────────────────────── */

int
main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    signal(SIGTERM, signal_handler);
    signal(SIGINT,  signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (!init_device())
        return 1;

    if (!setup_socket()) {
        cleanup();
        return 1;
    }

    printf("sc-fprintd ready\n");

    loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);

    printf("shutting down\n");
    cleanup();

    return 0;
}
