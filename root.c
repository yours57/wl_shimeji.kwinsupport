#define _GNU_SOURCE

#include <wl_shimeji/plugins.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-bus-vtable.h>
#include <unistd.h>
#include <stddef.h>

#include <uthash.h>

#include <sys/mman.h>

#define PLUGIN_VERSION "0.0.1"
#define KWIN_PLUGIN_NAME "WlShimeji.KWinSupport"

extern const unsigned char _binary_data_js_start[];
extern const unsigned char _binary_data_js_end[];
extern const unsigned char _binary_move_js_start[];
extern const unsigned char _binary_move_js_end[];
extern const unsigned char _binary_restore_js_start[];
extern const unsigned char _binary_restore_js_end[];
extern const unsigned char _binary_activate_js_start[];
extern const unsigned char _binary_activate_js_end[];

int main_script_id = -1;

static sd_bus* dbus = NULL;
static bool dbus_name_acquired = false;

struct fd_map {
    char name[128];
    int fd;
    UT_hash_handle hh;
};

struct fd_map* fd_map = NULL;

int move_id = -1;
int restore_id = -1;
int activate_id = -1;

int new_x = 0;
int new_y = 0;

plugin_t* self = NULL;

char window_internal_id[64] = {0};

static int cursor_handler(sd_bus_message *msg, void *udata, sd_bus_error* ret_err);
static int active_ie(sd_bus_message *msg, void* udata, sd_bus_error* ret_err);
static int new_ie_position(sd_bus_message *msg, void* udata, sd_bus_error* ret_err);
static int window_moved_hint(sd_bus_message *msg, void* udata, sd_bus_error* ret_err);

static bool write_all(int fd, const unsigned char* src, size_t len)
{
    while (len > 0) {
        ssize_t written = write(fd, src, len);
        if (written < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (written == 0) return false;

        src += written;
        len -= written;
    }

    return true;
}

static const sd_bus_vtable vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD(
        "cursor", "ii", "", cursor_handler, 0
    ),
    SD_BUS_METHOD(
        "active_ie", "sbiiii", "", active_ie, 0
    ),
    SD_BUS_METHOD(
        "new_ie_position", "", "sii", new_ie_position, 0
    ),
    SD_BUS_METHOD(
        "window_moved_hint", "", "", window_moved_hint, 0
    ),
    SD_BUS_VTABLE_END
};

set_cursor_pos_func set_cursor_cb = NULL;
set_active_ie_func set_ie_cb = NULL;
window_moved_hint_func window_moved_hint_cb = NULL;

static int register_kwin_plugin(const char* name, const unsigned char* src, size_t len) // Returns script_id or -1 on failure
{
    if (!dbus || !name || !src || !len) {
        WARN("[KWinSupport] register_kwin_plugin called with invalid arguments");
        return -1;
    }

    size_t name_len = strnlen(name, sizeof(((struct fd_map*)0)->name));
    if (name_len == sizeof(((struct fd_map*)0)->name)) {
        WARN("[KWinSupport] Script name is too long");
        return -1;
    }

    struct fd_map* fd_map_entry = NULL;
    HASH_FIND_STR(fd_map, name, fd_map_entry);
    bool new_fd_map_entry = false;
    if (!fd_map_entry) {
        fd_map_entry = calloc(1, sizeof(struct fd_map));
        if (!fd_map_entry) {
            WARN("[KWinSupport] Failed to allocate script state");
            return -1;
        }
        memcpy(fd_map_entry->name, name, name_len + 1);
        new_fd_map_entry = true;
    }

    char script_name[160] = {0};
    int script_name_len = snprintf(script_name, sizeof(script_name), "KWinSupport_%s.js", name);
    if (script_name_len < 0 || (size_t)script_name_len >= sizeof(script_name)) {
        WARN("[KWinSupport] Failed to construct script name");
        if (new_fd_map_entry) free(fd_map_entry);
        return -1;
    }

    int script_fd = memfd_create(script_name, 0);
    if (script_fd < 0) {
        WARN("[KWinSupport] Failed to create script memfd, %s", strerror(errno));
        if (new_fd_map_entry) free(fd_map_entry);
        return -1;
    }

    if (!write_all(script_fd, src, len)) {
        WARN("[KWinSupport] Failed to write script, %s", strerror(errno));
        close(script_fd);
        if (new_fd_map_entry) free(fd_map_entry);
        return -1;
    }

    pid_t pid = getpid();

    char tmpfile_path[128] = {0};
    snprintf(tmpfile_path, sizeof(tmpfile_path), "/proc/%d/fd/%d", pid, script_fd);

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = NULL;
    int retcode = sd_bus_call_method(
        dbus,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "loadScript",
        &err,
        &reply,
        "s",
        tmpfile_path
    );

    if (retcode < 0) {
        WARN("[KWinSupport] Failed to load script, %s", err.message ? err.message : strerror(-retcode));
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        close(script_fd);
        if (new_fd_map_entry) free(fd_map_entry);
        return -1;
    }

    int32_t script_id = -1;
    retcode = sd_bus_message_read(reply, "i", &script_id);
    if (retcode < 0 || script_id < 0) {
        if (retcode < 0) WARN("[KWinSupport] Failed to read script ID, %s", strerror(-retcode));
        else WARN("[KWinSupport] KWin rejected script %s", name);
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        close(script_fd);
        if (new_fd_map_entry) free(fd_map_entry);
        return -1;
    }

    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    if (new_fd_map_entry) {
        HASH_ADD_STR(fd_map, name, fd_map_entry);
    }
    else {
        close(fd_map_entry->fd);
    }
    fd_map_entry->fd = script_fd;

    return script_id;
}

static bool unregister_kwin_plugin(const char* name)
{
    if (!dbus || !name) return false;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = NULL;
    int retcode = sd_bus_call_method(
        dbus,
        "org.kde.KWin",
        "/Scripting",
        "org.kde.kwin.Scripting",
        "unloadScript",
        &err,
        &reply,
        "s",
        name
    );

    if (retcode < 0) {
        WARN("[KWinSupportPlugin] Failed to unregister script %s, %s", name, err.message ? err.message : strerror(-retcode));
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        return false;
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return true;
}

static bool unload_kwin_plugin(int script_id)
{
    if (!dbus || script_id < 0) return false;

    char script_path[128];
    snprintf(script_path, 128, "/Scripting/Script%d", script_id);

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = NULL;
    int retcode = sd_bus_call_method(
        dbus,
        "org.kde.KWin",
        script_path,
        "org.kde.kwin.Script",
        "stop",
        &err,
        &reply,
        NULL
    );

    if (retcode < 0) {
        WARN("[KWinSupportPlugin] Failed to stop script %d, %s", script_id, err.message ? err.message : strerror(-retcode));
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        return false;
    }
    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return true;
}

static bool start_kwin_script(int32_t script_id)
{
    if (!dbus) {
        WARN("[KWinSupport] Cannot start script without D-Bus");
        return false;
    }
    if (script_id < 0) {
        WARN("[KWinSupport] Cannot start invalid script ID %d", script_id);
        return false;
    }

    char script_path[128];
    snprintf(script_path, 128, "/Scripting/Script%d", script_id);

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = NULL;

    int retcode = sd_bus_call_method(
        dbus,
        "org.kde.KWin",
        script_path,
        "org.kde.kwin.Script",
        "run",
        &err,
        &reply,
        ""
    );
    if (retcode < 0) {
        WARN("[KWinSupport] Failed to run script on KWin, %s", err.message ? err.message : strerror(-retcode));
        sd_bus_error_free(&err);
        sd_bus_message_unref(reply);
        return false;
    }

    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return true;
}

static bool stop_kwin_script(int* script_id)
{
    if (!script_id || *script_id < 0) return true;

    int old_script_id = *script_id;
    *script_id = -1;
    return unload_kwin_plugin(old_script_id);
}

static void close_script_fds()
{
    struct fd_map* entry = NULL;
    struct fd_map* tmp = NULL;
    HASH_ITER(hh, fd_map, entry, tmp) {
        HASH_DEL(fd_map, entry);
        close(entry->fd);
        free(entry);
    }
}

static bool cleanup_kwin_support()
{
    static const char* script_names[] = {
        KWIN_PLUGIN_NAME,
        KWIN_PLUGIN_NAME ".move",
        KWIN_PLUGIN_NAME ".restore",
        KWIN_PLUGIN_NAME ".activate"
    };
    int* script_ids[] = {
        &main_script_id,
        &move_id,
        &restore_id,
        &activate_id
    };
    bool success = true;

    if (dbus && dbus_name_acquired) {
        for (size_t i = 0; i < sizeof(script_ids) / sizeof(script_ids[0]); i++) {
            if (!stop_kwin_script(script_ids[i])) success = false;
        }

        for (size_t i = 0; i < sizeof(script_names) / sizeof(script_names[0]); i++) {
            if (!unregister_kwin_plugin(script_names[i])) success = false;
        }
    }
    else {
        for (size_t i = 0; i < sizeof(script_ids) / sizeof(script_ids[0]); i++) {
            *script_ids[i] = -1;
        }
    }

    memset(window_internal_id, 0, sizeof(window_internal_id));
    new_x = 0;
    new_y = 0;
    if (set_cursor_cb) set_cursor_cb(0, 0);
    if (set_ie_cb) set_ie_cb(false, 0, 0, 0, 0);

    if (dbus) {
        if (dbus_name_acquired) {
            int retcode = sd_bus_release_name(dbus, "com.github.CluelessCatBurger.WlShimeji.KWinSupport");
            if (retcode < 0) {
                WARN("[KWinSupportPlugin] Failed to release D-Bus name, %s", strerror(-retcode));
                success = false;
            }
        }
        dbus_name_acquired = false;

        int retcode = sd_bus_flush(dbus);
        if (retcode < 0) {
            WARN("[KWinSupportPlugin] Failed to flush D-Bus, %s", strerror(-retcode));
            success = false;
        }
        sd_bus_close(dbus);
        dbus = sd_bus_unref(dbus);
    }

    close_script_fds();
    return success;
}

int wl_shimeji_plugin_init(plugin_t* _self, set_cursor_pos_func set_cursor, set_active_ie_func set_ie, window_moved_hint_func window_moved_hint)
{
    self = _self;
    set_cursor_cb = set_cursor;
    set_ie_cb = set_ie;
    window_moved_hint_cb = window_moved_hint;

    const char* DE = getenv("XDG_CURRENT_DESKTOP");
    if (!DE) {
        WARN("[KWinSupport] XDG_CURRENT_DESKTOP environment variable not set");
        goto fail;
    }

    if (strcmp("KDE", DE)) {
        WARN("[KWinSupport] Plugin requires KDE desktop environment");
        goto fail;
    }

    int retcode = sd_bus_default_user(&dbus);
    if (retcode < 0) {
        WARN("[KWinSupport] Failed to connect to D-Bus, %s", strerror(-retcode));
        goto fail;
    }

    const char* name = NULL;
    retcode = sd_bus_get_unique_name(dbus, &name);
    if (retcode < 0) {
        WARN("[KWinSupport] Failed to get unique name, %s", strerror(-retcode));
        goto fail;
    }

    DEBUG("[KWinSupport] Requesting com.github.CluelessCatBurger.WlShimeji.KWinSupport");
    retcode = sd_bus_request_name(dbus, "com.github.CluelessCatBurger.WlShimeji.KWinSupport", 0);
    if (retcode < 0) {
        WARN("[KWinSupport] Failed to request name, is wl_shimeji already running?");
        goto fail;
    }
    dbus_name_acquired = true;

    retcode = sd_bus_add_object_vtable(dbus, NULL, "/", "com.github.CluelessCatBurger.WlShimeji.KWinSupport.iface", vtable, NULL);
    if (retcode < 0) {
        WARN("[KWinSupport] sd-bus: Failed to add object vtable");
        goto fail;
    }

    // Try to unload old loaded script
    unregister_kwin_plugin(KWIN_PLUGIN_NAME);
    unregister_kwin_plugin(KWIN_PLUGIN_NAME ".move");
    unregister_kwin_plugin(KWIN_PLUGIN_NAME ".restore");
    unregister_kwin_plugin(KWIN_PLUGIN_NAME ".activate");

    main_script_id = register_kwin_plugin(KWIN_PLUGIN_NAME, _binary_data_js_start, _binary_data_js_end-_binary_data_js_start);
    if (main_script_id < 0) {
        WARN("[KWinSupport] Failed to register KWin plugin (data)");
        goto fail;
    }

    bool started = start_kwin_script(main_script_id);
    if (!started) {
        WARN("[KWinSupport] Failed to start KWin script");
        goto fail;
    }

    retcode = plugin_init(self, "KWinSupport", PLUGIN_VERSION, "CluelessCatBurger", "Window interaction support for KWin", version_to_i64(WL_SHIMEJI_PLUGIN_TARGET_VERSION));
    if (retcode < 0) goto fail;
    return retcode;

fail:
    cleanup_kwin_support();
    set_cursor_cb = NULL;
    set_ie_cb = NULL;
    window_moved_hint_cb = NULL;
    self = NULL;
    return -1;
}

int wl_shimeji_plugin_tick()
{
    if (!dbus) return -1;

    int retcode = 0;
    while ((retcode = sd_bus_process(dbus, NULL)) > 0) {
    }
    if (retcode < 0) {
        WARN("[KWinSupportPlugin] Failed to process D-Bus messages, %s", strerror(-retcode));
        return -1;
    }
    return 0;
}

static int cursor_handler(sd_bus_message *msg, void *udata, sd_bus_error* ret_err)
{
    int32_t new_x = 0;
    int32_t new_y = 0;
    (void)(udata);
    (void)(ret_err);

    int retcode = sd_bus_message_read(msg, "ii", &new_x, &new_y);
    if (retcode < 0) return retcode;
    if (set_cursor_cb) set_cursor_cb(new_x, new_y);

    return sd_bus_reply_method_return(msg, "");
}

void wl_shimeji_plugin_deinit(plugin_t* plugin)
{
    if (!plugin) plugin = self;

    bool success = cleanup_kwin_support();
    set_cursor_cb = NULL;
    set_ie_cb = NULL;
    window_moved_hint_cb = NULL;
    self = NULL;

    if (plugin) plugin_deinit(plugin);

    if (success) INFO("[KWinSupportPlugin] Successfully deinitialized.");
    else WARN("[KWinSupportPlugin] Deinitialized with cleanup errors.");
}

static int active_ie(sd_bus_message *msg, void* udata, sd_bus_error* ret_err)
{
    (void)(udata);
    (void)(ret_err);

    int is_active = false;
    int32_t x = 0;
    int32_t y = 0;
    int32_t width = 0;
    int32_t height = 0;
    char* wid = NULL;
    int retcode = sd_bus_message_read(msg, "sbiiii", &wid, &is_active, &x, &y, &width, &height);
    if (retcode < 0) return retcode;

    size_t wid_len = wid ? strnlen(wid, sizeof(window_internal_id)) : 0;
    if (wid_len == sizeof(window_internal_id) || width < 0 || height < 0) {
        WARN("[KWinSupport] Ignoring invalid active window data");
        memset(window_internal_id, 0, sizeof(window_internal_id));
        if (set_ie_cb) set_ie_cb(false, 0, 0, 0, 0);
        return sd_bus_reply_method_errorf(msg, SD_BUS_ERROR_INVALID_ARGS, "Invalid active window data");
    }

    if (wid_len) memcpy(window_internal_id, wid, wid_len + 1);
    else memset(window_internal_id, 0, sizeof(window_internal_id));
    if (set_ie_cb) set_ie_cb(is_active, x, y, width, height);

    return sd_bus_reply_method_return(msg, "");
}

static int run_kwin_script(const char* name, const unsigned char* src, size_t len, int* script_id)
{
    if (!stop_kwin_script(script_id)) {
        WARN("[KWinSupport] Failed to stop previous script (%s)", name);
    }

    *script_id = register_kwin_plugin(name, src, len);
    if (*script_id < 0) {
        WARN("[KWinSupport] Failed to register KWin plugin (%s)", name);
        return -1;
    }

    if (!start_kwin_script(*script_id)) {
        WARN("[KWinSupport] Failed to start KWin plugin (%s)", name);
        stop_kwin_script(script_id);
        unregister_kwin_plugin(name);
        return -1;
    }

    return 1;
}

int wl_shimeji_plugin_move(plugin_t* self, int x, int y)
{
    if (!self) return -1;

    new_x = x;
    new_y = y;

    return run_kwin_script(KWIN_PLUGIN_NAME ".move", _binary_move_js_start, _binary_move_js_end-_binary_move_js_start, &move_id);
}

int wl_shimeji_plugin_activate(plugin_t* self)
{
    if (!self) return -1;

    return run_kwin_script(KWIN_PLUGIN_NAME ".activate", _binary_activate_js_start, _binary_activate_js_end-_binary_activate_js_start, &activate_id);
}

int wl_shimeji_plugin_restore(plugin_t* self)
{
    if (!self) return -1;

    return run_kwin_script(KWIN_PLUGIN_NAME ".restore", _binary_restore_js_start, _binary_restore_js_end-_binary_restore_js_start, &restore_id);
}

static int new_ie_position(sd_bus_message *msg, void* udata, sd_bus_error* ret_err)
{
    (void)(udata);
    (void)(ret_err);

    int errcode = sd_bus_reply_method_return(msg, "sii", window_internal_id, new_x, new_y);
    return errcode;
}

static int window_moved_hint(sd_bus_message *msg, void* udata, sd_bus_error* ret_err)
{
    (void)(udata);
    (void)(ret_err);

    int errcode = sd_bus_reply_method_return(msg, "");
    new_x = INT32_MIN;
    new_y = INT32_MIN;
    if (window_moved_hint_cb) window_moved_hint_cb();

    return errcode;
}
