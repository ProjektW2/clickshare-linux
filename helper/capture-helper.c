/*
 * capture-helper: publishes one monitor, captured through the XDG ScreenCast
 * portal, to the shared-memory file that csdup.dll reads.
 *
 * Exit codes: 0 clean stop, 1 cancelled or portal unavailable, 2 session
 * closed or stream ended, 3 stream error or shared-memory write error.
 *
 * Build: sh scripts/build.sh
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <dbus/dbus.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>

#define PORTAL "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define SCREENCAST "org.freedesktop.portal.ScreenCast"
#define REQUEST "org.freedesktop.portal.Request"
#define SESSION "org.freedesktop.portal.Session"

enum { SOURCE_MONITOR = 1, CURSOR_HIDDEN = 1, CURSOR_EMBEDDED = 2, PERSIST_UNTIL_REVOKED = 2 };
enum { EXIT_OK = 0, EXIT_CANCELLED = 1, EXIT_CLOSED = 2, EXIT_STREAM = 3 };

#define SHM_MAGIC "CSDUP001"
#define SHM_HEADER_SIZE 4096
#define SHM_MAX_DIM 8192

struct shm_header
{
    char magic[8];
    uint32_t width, height, stride, generation, seq, reserved;
    uint64_t timestamp_ns;
};

_Static_assert(offsetof(struct shm_header, magic) == 0, "magic");
_Static_assert(offsetof(struct shm_header, width) == 8, "width");
_Static_assert(offsetof(struct shm_header, height) == 12, "height");
_Static_assert(offsetof(struct shm_header, stride) == 16, "stride");
_Static_assert(offsetof(struct shm_header, generation) == 20, "generation");
_Static_assert(offsetof(struct shm_header, seq) == 24, "seq");
_Static_assert(offsetof(struct shm_header, timestamp_ns) == 32, "timestamp_ns");
_Static_assert(sizeof(struct shm_header) <= SHM_HEADER_SIZE, "header size");
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the shared-memory contract is little-endian");

struct frames
{
    const char *path;
    int fd;
    uint8_t *map;
    size_t size;
    uint32_t width, height, generation, seq;
};

struct option_value
{
    const char *key;
    int type;
    union { const char *s; dbus_uint32_t u; dbus_bool_t b; } v;
};

static struct
{
    struct pw_main_loop *loop;
    DBusConnection *bus;
    char *portal_owner, *session;
    struct { const char *paths[2]; DBusMessage *response; } request;
    struct pw_stream *stream;
    struct spa_video_info_raw format;
    bool accept, warned;
    struct frames frames;
    bool trace;
    unsigned count;
    uint64_t trace_start;
    bool stopped;
    int code;
} app = { .frames.fd = -1 };

__attribute__((format(printf, 1, 2)))
static void logmsg(const char *fmt, ...)
{
    va_list ap;

    fputs("capture-helper: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void stop(int code, const char *msg)
{
    if (app.stopped) return;
    if (msg) logmsg("%s", msg);
    app.stopped = true;
    app.code = code;
    pw_main_loop_quit(app.loop);
}

static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ---------------------------------------------------------------- */

static bool frames_map(struct frames *f, size_t size)
{
    struct stat st;
    void *map;
    int err;

    if (fstat(f->fd, &st)) return false;
    /* Allocates the pages now, so a full /dev/shm is an error here and not a SIGBUS in the copy. */
    if ((uint64_t)st.st_size < size && (err = posix_fallocate(f->fd, 0, (off_t)size)))
    {
        errno = err;
        return false;
    }
    if (f->size >= size) return true;
    if ((map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, f->fd, 0)) == MAP_FAILED) return false;
    if (f->map) munmap(f->map, f->size);
    f->map = map;
    f->size = size;
    return true;
}

/* Built under a temporary name and renamed into place, so a helper of an
 * earlier session that still has the path open keeps its own inode and
 * cannot truncate or unlink this one. */
static bool frames_create(struct frames *f, const struct shm_header *h, size_t size)
{
    char staging[PATH_MAX];
    int err;

    if ((size_t)snprintf(staging, sizeof(staging), "%s.new-%d", f->path, (int)getpid()) >= sizeof(staging))
    {
        errno = ENAMETOOLONG;
        return false;
    }
    if ((f->fd = open(staging, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644)) < 0) return false;
    if (frames_map(f, size))
    {
        memcpy(f->map, h, sizeof(*h));
        if (!rename(staging, f->path)) return true;
    }
    err = errno;
    unlink(staging);
    if (f->map) munmap(f->map, f->size);
    close(f->fd);
    f->fd = -1;
    f->map = NULL;
    f->size = 0;
    errno = err;
    return false;
}

static bool frames_set_geometry(struct frames *f, uint32_t width, uint32_t height)
{
    struct shm_header h = { .width = width, .height = height, .stride = width * 4, .generation = f->generation + 1 };
    const size_t size = SHM_HEADER_SIZE + 2 * (size_t)h.stride * height;
    struct shm_header *live;

    memcpy(h.magic, SHM_MAGIC, sizeof(h.magic));
    if (f->fd < 0)
    {
        if (!frames_create(f, &h, size)) return false;
    }
    else
    {
        live = (struct shm_header *)f->map;
        live->width = h.width;
        live->height = h.height;
        live->stride = h.stride;
        if (!frames_map(f, size)) return false;
        live = (struct shm_header *)f->map;
        __atomic_store_n(&live->generation, h.generation, __ATOMIC_RELEASE);
    }
    f->width = width;
    f->height = height;
    f->generation = h.generation;
    logmsg("stream %ux%u stride %u", width, height, h.stride);
    return true;
}

static bool frames_write(struct frames *f, uint32_t width, uint32_t height, const uint8_t *src, size_t src_stride,
        bool force_alpha)
{
    const size_t stride = (size_t)width * 4;
    struct shm_header *h;
    uint8_t *dst;
    uint32_t x, y, pixel;

    if ((f->width != width || f->height != height) && !frames_set_geometry(f, width, height)) return false;
    h = (struct shm_header *)f->map;
    dst = f->map + SHM_HEADER_SIZE + ((f->seq + 1) % 2) * stride * height;
    for (y = 0; y < height; ++y, src += src_stride, dst += stride)
    {
        if (!force_alpha)
        {
            memcpy(dst, src, stride);
            continue;
        }
        for (x = 0; x < width; ++x)
        {
            memcpy(&pixel, src + 4 * x, 4);
            pixel |= 0xff000000u;
            memcpy(dst + 4 * x, &pixel, 4);
        }
    }
    h->timestamp_ns = now_ns();
    __atomic_store_n(&h->seq, ++f->seq, __ATOMIC_RELEASE);
    return true;
}

/* The launcher of the next session may already have replaced the file
 * with its own helper's, so only an inode this helper created gets unlinked. */
static void frames_remove(struct frames *f)
{
    struct stat own, at_path;
    bool ours;

    if (f->fd < 0) return;
    ours = !fstat(f->fd, &own) && !stat(f->path, &at_path)
            && own.st_dev == at_path.st_dev && own.st_ino == at_path.st_ino;
    if (f->map) munmap(f->map, f->size);
    close(f->fd);
    f->fd = -1;
    f->map = NULL;
    if (ours) unlink(f->path);
}

/* ---------------------------------------------------------------- */

static void on_message(DBusMessage *m)
{
    const char *path = dbus_message_get_path(m);
    int i;

    if (dbus_message_is_signal(m, DBUS_INTERFACE_LOCAL, "Disconnected"))
    {
        stop(EXIT_CLOSED, "session bus disconnected");
        return;
    }
    if (!path || !app.portal_owner || !dbus_message_has_sender(m, app.portal_owner)) return;
    if (dbus_message_is_signal(m, REQUEST, "Response") && !app.request.response)
    {
        for (i = 0; i < 2; ++i)
            if (app.request.paths[i] && !strcmp(path, app.request.paths[i]))
                app.request.response = dbus_message_ref(m);
    }
    else if (dbus_message_is_signal(m, SESSION, "Closed") && app.session && !strcmp(path, app.session))
        stop(EXIT_CLOSED, "portal session closed");
}

static void drain_bus(void)
{
    DBusMessage *m;

    while ((m = dbus_connection_pop_message(app.bus)))
    {
        on_message(m);
        dbus_message_unref(m);
    }
}

static void on_bus_io(void *data, int fd, uint32_t mask)
{
    (void)data; (void)fd; (void)mask;
    if (!dbus_connection_read_write(app.bus, 0)) stop(EXIT_CLOSED, "session bus disconnected");
    drain_bus();
}

static void on_signal(void *data, int number)
{
    (void)data; (void)number;
    stop(EXIT_OK, NULL);
}

/* Sends m, consumes it, and returns the reply if it has the expected signature. */
static DBusMessage *call(DBusMessage *m, const char *signature)
{
    DBusError err = DBUS_ERROR_INIT;
    const char *member = dbus_message_get_member(m);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(app.bus, m, DBUS_TIMEOUT_USE_DEFAULT, &err);

    if (!reply)
    {
        logmsg("screen-cast portal unavailable: %s: %s", member, err.message ? err.message : "no reply");
        dbus_error_free(&err);
    }
    else if (!dbus_message_has_signature(reply, signature))
    {
        logmsg("screen-cast portal unavailable: %s replied '%s', expected '%s'", member,
                dbus_message_get_signature(reply), signature);
        dbus_message_unref(reply);
        reply = NULL;
    }
    dbus_message_unref(m);
    return reply;
}

static DBusMessage *portal_call(const char *method, const char *session, bool parent_window,
        const struct option_value *options, size_t count, const char *signature)
{
    DBusMessage *m = dbus_message_new_method_call(PORTAL, PORTAL_PATH, SCREENCAST, method);
    DBusMessageIter args, dict, entry, variant;
    const char *parent = "";
    char type[2] = "";
    bool ok = m != NULL;
    size_t i;

    if (!ok) return NULL;
    dbus_message_iter_init_append(m, &args);
    if (session) ok &= dbus_message_iter_append_basic(&args, DBUS_TYPE_OBJECT_PATH, &session);
    if (parent_window) ok &= dbus_message_iter_append_basic(&args, DBUS_TYPE_STRING, &parent);
    ok &= dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{sv}", &dict);
    for (i = 0; ok && i < count; ++i)
    {
        type[0] = (char)options[i].type;
        ok &= dbus_message_iter_open_container(&dict, DBUS_TYPE_DICT_ENTRY, NULL, &entry);
        ok &= dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &options[i].key);
        ok &= dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, type, &variant);
        ok &= dbus_message_iter_append_basic(&variant, options[i].type, &options[i].v);
        ok &= dbus_message_iter_close_container(&entry, &variant);
        ok &= dbus_message_iter_close_container(&dict, &entry);
    }
    if (ok) ok &= dbus_message_iter_close_container(&args, &dict);
    if (!ok)
    {
        logmsg("%s: out of memory", method);
        dbus_message_unref(m);
        return NULL;
    }
    return call(m, signature);
}

/* The Response signal can be emitted before the method call returns, so the
 * request path is predicted from the handle token. Signals that arrive during
 * the call stay queued until drain_bus(), when both paths are known. Returns
 * the Response message of a successful request, positioned by results(). */
static DBusMessage *portal_request(const char *method, const char *session, bool parent_window,
        const struct option_value *options, size_t count)
{
    struct option_value all[8];
    char token[64], sender[256], predicted[512];
    DBusMessage *reply, *response;
    DBusMessageIter it;
    dbus_uint32_t code;
    char *p;

    snprintf(token, sizeof(token), "csdup_%s_%d", method, (int)getpid());
    for (p = token; *p; ++p) *p = (char)tolower((unsigned char)*p);
    snprintf(sender, sizeof(sender), "%s", dbus_bus_get_unique_name(app.bus) + 1);
    for (p = sender; *p; ++p) if (*p == '.') *p = '_';
    snprintf(predicted, sizeof(predicted), PORTAL_PATH "/request/%s/%s", sender, token);

    memcpy(all, options, count * sizeof(*options));
    all[count] = (struct option_value){ "handle_token", DBUS_TYPE_STRING, { .s = token } };
    app.request.paths[0] = predicted;
    if (!(reply = portal_call(method, session, parent_window, all, count + 1, "o")))
    {
        app.request.paths[0] = NULL;
        return NULL;
    }
    dbus_message_get_args(reply, NULL, DBUS_TYPE_OBJECT_PATH, &app.request.paths[1], DBUS_TYPE_INVALID);

    drain_bus();
    pw_loop_enter(pw_main_loop_get_loop(app.loop));
    while (!app.stopped && !app.request.response) pw_loop_iterate(pw_main_loop_get_loop(app.loop), -1);
    pw_loop_leave(pw_main_loop_get_loop(app.loop));
    response = app.request.response;
    memset(&app.request, 0, sizeof(app.request));
    dbus_message_unref(reply);

    if (!response) return NULL;
    if (!dbus_message_has_signature(response, "ua{sv}"))
    {
        logmsg("%s: malformed response '%s'", method, dbus_message_get_signature(response));
        dbus_message_unref(response);
        return NULL;
    }
    dbus_message_iter_init(response, &it);
    dbus_message_iter_get_basic(&it, &code);
    if (code)
    {
        if (code == 1) logmsg("%s cancelled by the user", method);
        else logmsg("%s failed (response %u)", method, code);
        dbus_message_unref(response);
        return NULL;
    }
    return response;
}

static void results(DBusMessage *response, DBusMessageIter *dict)
{
    DBusMessageIter it;

    dbus_message_iter_init(response, &it);
    dbus_message_iter_next(&it);
    dbus_message_iter_recurse(&it, dict);
}

/* dict iterates the entries of an a{sv}; value is set to the content of the variant. */
static bool dict_find(const DBusMessageIter *dict, const char *key, int type, DBusMessageIter *value)
{
    DBusMessageIter it = *dict, entry;
    const char *name;

    for (; dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&it))
    {
        dbus_message_iter_recurse(&it, &entry);
        dbus_message_iter_get_basic(&entry, &name);
        if (strcmp(name, key)) continue;
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, value);
        return dbus_message_iter_get_arg_type(value) == type;
    }
    return false;
}

static bool portal_property(const char *name, dbus_uint32_t *value)
{
    DBusMessage *m = dbus_message_new_method_call(PORTAL, PORTAL_PATH, DBUS_INTERFACE_PROPERTIES, "Get"), *reply;
    const char *iface = SCREENCAST;
    DBusMessageIter it, variant;
    bool ok;

    if (!m || !dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID))
    {
        if (m) dbus_message_unref(m);
        return false;
    }
    if (!(reply = call(m, "v"))) return false;
    dbus_message_iter_init(reply, &it);
    dbus_message_iter_recurse(&it, &variant);
    if ((ok = dbus_message_iter_get_arg_type(&variant) == DBUS_TYPE_UINT32))
        dbus_message_iter_get_basic(&variant, value);
    else
        logmsg("screen-cast portal unavailable: property %s is not a u32", name);
    dbus_message_unref(reply);
    return ok;
}

/* Signals carry the unique name of the sender, not the well-known one. */
static bool resolve_portal_owner(void)
{
    DBusMessage *m = dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS, DBUS_INTERFACE_DBUS,
            "GetNameOwner"), *reply;
    const char *name = PORTAL, *owner;

    if (!m || !dbus_message_append_args(m, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID))
    {
        if (m) dbus_message_unref(m);
        return false;
    }
    if (!(reply = call(m, "s"))) return false;
    dbus_message_get_args(reply, NULL, DBUS_TYPE_STRING, &owner, DBUS_TYPE_INVALID);
    app.portal_owner = strdup(owner);
    dbus_message_unref(reply);
    return app.portal_owner != NULL;
}

/* ---------------------------------------------------------------- */

static bool token_path(char *out, size_t size)
{
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    int n;

    if (config && config[0] == '/') n = snprintf(out, size, "%s/clickshare-linux/restore-token", config);
    else if (home && home[0] == '/') n = snprintf(out, size, "%s/.config/clickshare-linux/restore-token", home);
    else return false;
    return (size_t)n < size;
}

static bool load_token(char *out, size_t size)
{
    char path[PATH_MAX], *start = out, *end;
    FILE *f;
    size_t n;

    if (!token_path(path, sizeof(path)) || !(f = fopen(path, "r"))) return false;
    n = fread(out, 1, size - 1, f);
    fclose(f);
    out[n] = 0;
    while (isspace((unsigned char)*start)) ++start;
    end = start + strlen(start);
    while (end > start && isspace((unsigned char)end[-1])) --end;
    *end = 0;
    memmove(out, start, (size_t)(end - start) + 1);
    return *out && dbus_validate_utf8(out, NULL);
}

static void save_token(const char *token)
{
    char path[PATH_MAX], *p;
    const size_t len = strlen(token);
    int fd;

    if (!token_path(path, sizeof(path))) return;
    for (p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/'))
    {
        *p = 0;
        mkdir(path, 0700);
        *p = '/';
    }
    if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0
            || fchmod(fd, 0600) || write(fd, token, len) != (ssize_t)len)
        logmsg("cannot save the restore token to %s: %s", path, strerror(errno));
    if (fd >= 0) close(fd);
}

static bool open_session(int *pw_fd, uint32_t *node)
{
    struct option_value options[5];
    char handle[64], saved[1024], *signature;
    const char *session, *token;
    dbus_uint32_t version, cursor_modes;
    DBusMessage *response;
    DBusMessageIter dict, value, streams, stream;
    DBusError err = DBUS_ERROR_INIT;
    size_t count = 0;
    bool ok;

    if (!portal_property("version", &version) || !portal_property("AvailableCursorModes", &cursor_modes)
            || !resolve_portal_owner())
        return false;
    dbus_bus_add_match(app.bus, "type='signal',sender='" PORTAL "',interface='" REQUEST "',member='Response'", &err);
    if (!dbus_error_is_set(&err))
        dbus_bus_add_match(app.bus, "type='signal',sender='" PORTAL "',interface='" SESSION "',member='Closed'", &err);
    if (dbus_error_is_set(&err))
    {
        logmsg("screen-cast portal unavailable: %s", err.message);
        dbus_error_free(&err);
        return false;
    }

    snprintf(handle, sizeof(handle), "csdup_session_%d", (int)getpid());
    options[0] = (struct option_value){ "session_handle_token", DBUS_TYPE_STRING, { .s = handle } };
    if (!(response = portal_request("CreateSession", NULL, false, options, 1))) return false;
    results(response, &dict);
    /* The portal declares session_handle as a string, not as an object path. */
    if ((ok = dict_find(&dict, "session_handle", DBUS_TYPE_STRING, &value)
            || dict_find(&dict, "session_handle", DBUS_TYPE_OBJECT_PATH, &value)))
    {
        dbus_message_iter_get_basic(&value, &session);
        ok = dbus_validate_path(session, NULL) && (app.session = strdup(session));
    }
    dbus_message_unref(response);
    if (!ok)
    {
        logmsg("CreateSession: no valid session_handle in the response");
        return false;
    }

    options[count++] = (struct option_value){ "types", DBUS_TYPE_UINT32, { .u = SOURCE_MONITOR } };
    options[count++] = (struct option_value){ "multiple", DBUS_TYPE_BOOLEAN, { .b = FALSE } };
    options[count++] = (struct option_value){ "cursor_mode", DBUS_TYPE_UINT32,
            { .u = cursor_modes & CURSOR_EMBEDDED ? CURSOR_EMBEDDED : CURSOR_HIDDEN } };
    if (version >= 4)
    {
        options[count++] = (struct option_value){ "persist_mode", DBUS_TYPE_UINT32, { .u = PERSIST_UNTIL_REVOKED } };
        if (load_token(saved, sizeof(saved)))
            options[count++] = (struct option_value){ "restore_token", DBUS_TYPE_STRING, { .s = saved } };
    }
    if (!(response = portal_request("SelectSources", app.session, false, options, count))) return false;
    dbus_message_unref(response);

    if (!(response = portal_request("Start", app.session, true, NULL, 0))) return false;
    results(response, &dict);
    if (dict_find(&dict, "restore_token", DBUS_TYPE_STRING, &value))
    {
        dbus_message_iter_get_basic(&value, &token);
        save_token(token);
    }
    if ((ok = dict_find(&dict, "streams", DBUS_TYPE_ARRAY, &value)))
    {
        signature = dbus_message_iter_get_signature(&value);
        ok = signature && !strcmp(signature, "a(ua{sv})");
        dbus_free(signature);
    }
    if (ok)
    {
        dbus_message_iter_recurse(&value, &streams);
        if ((ok = dbus_message_iter_get_arg_type(&streams) == DBUS_TYPE_STRUCT))
        {
            dbus_message_iter_recurse(&streams, &stream);
            dbus_message_iter_get_basic(&stream, node);
        }
    }
    dbus_message_unref(response);
    if (!ok)
    {
        logmsg("Start: no stream in the response");
        return false;
    }

    if (!(response = portal_call("OpenPipeWireRemote", app.session, false, NULL, 0, "h"))) return false;
    dbus_message_get_args(response, NULL, DBUS_TYPE_UNIX_FD, pw_fd, DBUS_TYPE_INVALID);
    dbus_message_unref(response);
    return true;
}

/* ---------------------------------------------------------------- */

static void on_state_changed(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    char msg[256];

    (void)data; (void)old;
    if (state == PW_STREAM_STATE_ERROR)
    {
        snprintf(msg, sizeof(msg), "stream error: %s", error ? error : "unknown");
        stop(EXIT_STREAM, msg);
    }
    else if (state == PW_STREAM_STATE_UNCONNECTED)
        stop(EXIT_CLOSED, "stream ended");
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    uint8_t buffer[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    const struct spa_video_info_raw *f = &app.format;

    (void)data;
    if (!param || id != SPA_PARAM_Format) return;
    app.accept = false;
    if (spa_format_video_raw_parse(param, &app.format) < 0
            || (f->format != SPA_VIDEO_FORMAT_BGRA && f->format != SPA_VIDEO_FORMAT_BGRx))
    {
        logmsg("refusing a stream format that is neither BGRA nor BGRx");
        return;
    }
    if (!f->size.width || !f->size.height || f->size.width > SHM_MAX_DIM || f->size.height > SHM_MAX_DIM)
        logmsg("refusing %ux%u frames (limit %dx%d)", f->size.width, f->size.height, SHM_MAX_DIM, SHM_MAX_DIM);
    else
        app.accept = true;

    /* Memory buffers only: the frame is copied on the CPU, so a DMA-BUF would be of no use. */
    params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
    pw_stream_update_params(app.stream, params, 1);
}

/* MAP_BUFFERS does not map every memfd: libpipewire 1.6 leaves data NULL for the
 * buffers of mutter 46, where 1.0 mapped them. So the helper maps them itself. */
static void on_add_buffer(void *data, struct pw_buffer *b)
{
    const struct spa_data *d = b->buffer->n_datas ? &b->buffer->datas[0] : NULL;
    void *map;

    (void)data;
    b->user_data = NULL;
    if (!d || d->data || d->type != SPA_DATA_MemFd || d->fd < 0 || !d->maxsize) return;
    map = mmap(NULL, (size_t)d->mapoffset + d->maxsize, PROT_READ, MAP_SHARED, (int)d->fd, 0);
    if (map == MAP_FAILED)
        logmsg("cannot map a stream buffer: %s", strerror(errno));
    else
        b->user_data = map;
}

static void on_remove_buffer(void *data, struct pw_buffer *b)
{
    const struct spa_data *d = &b->buffer->datas[0];

    (void)data;
    if (b->user_data) munmap(b->user_data, (size_t)d->mapoffset + d->maxsize);
    b->user_data = NULL;
}

static void publish(const struct pw_buffer *pwb)
{
    const struct spa_buffer *buffer = pwb->buffer;
    const struct spa_data *d = buffer->n_datas ? &buffer->datas[0] : NULL;
    const uint8_t *pixels = !d ? NULL : d->data ? d->data
            : pwb->user_data ? (const uint8_t *)pwb->user_data + d->mapoffset : NULL;
    const uint32_t width = app.format.size.width, height = app.format.size.height;
    uint64_t now, offset, size, stride;
    char msg[PATH_MAX + 128];

    if (!app.accept || !d) return;
    if (!pixels)
    {
        if (!app.warned) logmsg("skipping buffers of type %u that are not mapped", d->type);
        app.warned = true;
        return;
    }
    if (!d->chunk || !d->chunk->size || (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) return;
    offset = SPA_MIN(d->chunk->offset, d->maxsize);
    size = SPA_MIN(d->chunk->size, d->maxsize - offset);
    stride = d->chunk->stride > 0 ? (uint64_t)d->chunk->stride : (uint64_t)width * 4;
    if (stride < (uint64_t)width * 4 || (height - 1) * stride + (uint64_t)width * 4 > size)
    {
        if (!app.warned)
            logmsg("skipping buffers too small for %ux%u (size %u, stride %d)", width, height,
                    d->chunk->size, d->chunk->stride);
        app.warned = true;
        return;
    }
    if (!frames_write(&app.frames, width, height, pixels + offset, stride,
            app.format.format == SPA_VIDEO_FORMAT_BGRx))
    {
        snprintf(msg, sizeof(msg), "cannot write %s: %s", app.frames.path, strerror(errno));
        stop(EXIT_STREAM, msg);
        return;
    }
    if (app.trace && ++app.count % 300 == 0)
    {
        now = now_ns();
        logmsg("%.1f fps", 300e9 / (double)(now - app.trace_start));
        app.trace_start = now;
    }
}

static void on_process(void *data)
{
    struct pw_buffer *newest = NULL, *b;

    (void)data;
    while ((b = pw_stream_dequeue_buffer(app.stream)))
    {
        if (newest) pw_stream_queue_buffer(app.stream, newest);
        newest = b;
    }
    if (!newest) return;
    publish(newest);
    pw_stream_queue_buffer(app.stream, newest);
}

static const struct pw_stream_events stream_events =
{
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .add_buffer = on_add_buffer,
    .remove_buffer = on_remove_buffer,
    .process = on_process,
};

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)data; (void)seq;
    if (id == PW_ID_CORE && res == -EPIPE) stop(EXIT_CLOSED, "PipeWire connection closed");
    else logmsg("PipeWire error on object %u: %s", id, message);
}

static const struct pw_core_events core_events =
{
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

/* Takes ownership of pw_fd. */
static bool start_stream(struct pw_context *context, struct pw_core **core, int pw_fd, uint32_t node,
        struct spa_hook *core_hook, struct spa_hook *stream_hook)
{
    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];

    if (!(*core = pw_context_connect_fd(context, pw_fd, NULL, 0)))
    {
        logmsg("cannot connect to PipeWire: %s", strerror(errno));
        return false;
    }
    pw_core_add_listener(*core, core_hook, &core_events, NULL);
    app.stream = pw_stream_new(*core, "clickshare-capture", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
    if (!app.stream)
    {
        logmsg("cannot create the stream: %s", strerror(errno));
        return false;
    }
    pw_stream_add_listener(app.stream, stream_hook, &stream_events, NULL);
    params[0] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
            SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
            SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
            SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_BGRx),
            SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1920, 1080),
                    &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(65536, 65536)),
            SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(30, 1),
                    &SPA_FRACTION(0, 1), &SPA_FRACTION(1000, 1)));
    /* The portal hands out a node id. The target.object property matches only a
     * serial or a name, so the id goes into the target argument. */
    if (pw_stream_connect(app.stream, PW_DIRECTION_INPUT, node,
            PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1) < 0)
    {
        logmsg("cannot connect the stream to node %u", node);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- */

static void usage(FILE *out)
{
    fputs("usage: capture-helper [--shm PATH] [--trace]\n\n"
          "Publish one monitor, captured via the ScreenCast portal, to csdup.dll's shared memory.\n\n"
          "  --shm PATH  shared-memory file (default: $CSDUP_CAPTURE or /dev/shm/clickshare-capture)\n"
          "  --trace     log the delivered frame rate every 300 frames\n"
          "  --help      show this help\n", out);
}

static bool directory_writable(const char *path)
{
    char copy[PATH_MAX];

    if ((size_t)snprintf(copy, sizeof(copy), "%s", path) >= sizeof(copy))
    {
        errno = ENAMETOOLONG;
        return false;
    }
    return !access(dirname(copy), W_OK | X_OK);
}

int main(int argc, char **argv)
{
    static const struct option long_options[] =
    {
        { "shm", required_argument, NULL, 's' },
        { "trace", no_argument, NULL, 't' },
        { "help", no_argument, NULL, 'h' },
        { 0 },
    };
    const char *env = getenv("CSDUP_CAPTURE");
    struct pw_context *context = NULL;
    struct pw_core *core = NULL;
    struct pw_loop *loop;
    struct spa_hook core_hook, stream_hook;
    DBusError err = DBUS_ERROR_INIT;
    int opt, bus_fd, pw_fd = -1, code = EXIT_CANCELLED;
    uint32_t node = 0;

    app.frames.path = env && *env ? env : "/dev/shm/clickshare-capture";
    while ((opt = getopt_long(argc, argv, "h", long_options, NULL)) != -1)
    {
        switch (opt)
        {
        case 's': app.frames.path = optarg; break;
        case 't': app.trace = true; break;
        case 'h': usage(stdout); return EXIT_OK;
        default: usage(stderr); return 2;
        }
    }
    if (optind < argc)
    {
        usage(stderr);
        return 2;
    }
    /* Checked before the portal dialog, so the user is not asked to pick a screen for nothing. */
    if (!directory_writable(app.frames.path))
    {
        logmsg("cannot write %s: %s", app.frames.path, strerror(errno));
        return EXIT_STREAM;
    }

    pw_init(NULL, NULL);
    if (!(app.loop = pw_main_loop_new(NULL)))
    {
        logmsg("cannot create the event loop: %s", strerror(errno));
        return EXIT_STREAM;
    }
    loop = pw_main_loop_get_loop(app.loop);
    pw_loop_add_signal(loop, SIGINT, on_signal, NULL);
    pw_loop_add_signal(loop, SIGTERM, on_signal, NULL);

    if (!(app.bus = dbus_bus_get(DBUS_BUS_SESSION, &err)))
    {
        logmsg("screen-cast portal unavailable: %s", err.message);
        dbus_error_free(&err);
        goto done;
    }
    dbus_connection_set_exit_on_disconnect(app.bus, FALSE);
    if (!dbus_connection_get_unix_fd(app.bus, &bus_fd)
            || !pw_loop_add_io(loop, bus_fd, SPA_IO_IN | SPA_IO_ERR | SPA_IO_HUP, false, on_bus_io, NULL))
    {
        logmsg("cannot watch the session bus");
        goto done;
    }

    if (!open_session(&pw_fd, &node)) goto done;
    logmsg("portal session ready, PipeWire node %u", node);

    code = EXIT_STREAM;
    app.trace_start = now_ns();
    if (!(context = pw_context_new(loop, NULL, 0)))
    {
        logmsg("cannot create the PipeWire context: %s", strerror(errno));
        close(pw_fd);
        goto done;
    }
    if (!start_stream(context, &core, pw_fd, node, &core_hook, &stream_hook)) goto done;
    drain_bus();
    if (!app.stopped) pw_main_loop_run(app.loop);
    code = EXIT_OK;

done:
    if (app.stopped) code = app.code;
    app.stopped = true;
    if (app.stream) pw_stream_destroy(app.stream);
    if (core) pw_core_disconnect(core);
    if (context) pw_context_destroy(context);
    pw_main_loop_destroy(app.loop);
    pw_deinit();
    frames_remove(&app.frames);
    if (app.bus) dbus_connection_unref(app.bus);
    free(app.portal_owner);
    free(app.session);
    return code;
}
