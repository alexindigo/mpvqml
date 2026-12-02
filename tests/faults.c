#define _GNU_SOURCE
#include "faults.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* All interposition is confined to an explicitly preloaded native child. */
static atomic_int armed;
static atomic_int failure_thread;
struct FaultControl {
    atomic_int fault_flags;
    atomic_int barrier_released;
    atomic_long fault_counters[FaultCounterCount];
};
static struct FaultControl local_control, *control = &local_control;
#define flags (control->fault_flags)
#define counters (control->fault_counters)

// Cross exec only for explicit capture tests. Playback-only fixtures keep
// their existing in-process state and barriers.
__attribute__((constructor)) static void map_capture_controls(void)
{
    const char *path = getenv("MPVQML_TEST_CAPTURE_CONTROLS");
    if (!path)
        return;
    int fd = open(path, O_RDWR | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) < 0 || info.st_size < sizeof(*control))
        _exit(91);
    void *mapping = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (mapping == MAP_FAILED)
        _exit(91);
    control = mapping;
}
static pthread_mutex_t barrier_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t barrier_changed = PTHREAD_COND_INITIALIZER;
static int released;
static pthread_key_t tls_key;
static pthread_once_t tls_once = PTHREAD_ONCE_INIT;
static int tls_error;
static char watched_path[4096];
static _Atomic(FILE *) watched_stream;
static _Thread_local int watched_fd = -1;
static atomic_uintptr_t last_destroyed_handle;
static atomic_uintptr_t latest_helper_handle;
static pthread_mutex_t render_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct {
    mpv_render_context *context;
    pthread_t thread;
    int registered;
} render_owners[32];

int mpvqml_fault_watch_file(const char *path)
{
    if (!path || strlen(path) >= sizeof(watched_path))
        return EINVAL;
    pthread_mutex_lock(&barrier_mutex);
    strcpy(watched_path, path);
    pthread_mutex_unlock(&barrier_mutex);
    return 0;
}

static const char *const mpv_symbols[] = {
    "mpv_create", "mpv_set_option_string", "mpv_initialize", "mpv_destroy", "mpv_terminate_destroy"
};
enum { MpvSymbolCount = sizeof(mpv_symbols) / sizeof(*mpv_symbols) };
static void *bound_symbols[MpvSymbolCount];
static atomic_int scope_bound;

int mpvqml_fault_bind_scope(void *consumer)
{
    if (!consumer || atomic_load(&scope_bound))
        return EINVAL;
    Dl_info fixture;
    if (!dladdr((void *)&mpvqml_fault_bind_scope, &fixture))
        return EINVAL;
    dlerror();
    void *anchor = dlsym(consumer, "mpv_error_string");
    const char *error = dlerror();
    Dl_info libmpv;
    if (error || !anchor || !dladdr(anchor, &libmpv)
        || !libmpv.dli_fbase || libmpv.dli_fbase == fixture.dli_fbase)
        return EINVAL;
    void *resolved[MpvSymbolCount];
    for (int i = 0; i < MpvSymbolCount; ++i) {
        dlerror();
        resolved[i] = dlsym(consumer, mpv_symbols[i]);
        error = dlerror();
        Dl_info identity;
        if (error || !resolved[i] || !dladdr(resolved[i], &identity)
            || identity.dli_fbase != libmpv.dli_fbase)
            return EINVAL;
    }
    memcpy(bound_symbols, resolved, sizeof(resolved));
    atomic_store_explicit(&scope_bound, 1, memory_order_release);
    /* No consumer handle/loader reference is retained. Production pinning
       must keep these checked libmpv addresses valid after consumer unload. */
    return 0;
}

static void *required_symbol(const char *name)
{
    if (atomic_load_explicit(&scope_bound, memory_order_acquire)) {
        for (int i = 0; i < MpvSymbolCount; ++i)
            if (strcmp(name, mpv_symbols[i]) == 0)
                return bound_symbols[i];
    }
    dlerror();
    void *symbol = dlsym(RTLD_NEXT, name);
    if (dlerror() || !symbol)
        _exit(90);
    return symbol;
}

void mpvqml_fault_configure(int faults, int fail_thread)
{
    atomic_store(&flags, faults);
    atomic_store(&failure_thread, fail_thread);
    atomic_store(&armed, 1);
}

long mpvqml_fault_counter(int counter)
{
    return counter >= 0 && counter < FaultCounterCount
        ? atomic_load(&counters[counter]) : -1;
}

static void await_release(int entered, int completed)
{
    if (control != &local_control) {
        atomic_fetch_add(&counters[entered], 1);
        const struct timespec step = {0, 1000000};
        while (!atomic_load(&control->barrier_released))
            nanosleep(&step, NULL);
        if (completed >= 0)
            atomic_fetch_add(&counters[completed], 1);
        return;
    }
    pthread_mutex_lock(&barrier_mutex);
    atomic_fetch_add(&counters[entered], 1);
    while (!released)
        pthread_cond_wait(&barrier_changed, &barrier_mutex);
    pthread_mutex_unlock(&barrier_mutex);
    if (completed >= 0)
        atomic_fetch_add(&counters[completed], 1);
}

void mpvqml_fault_release(void)
{
    atomic_store(&control->barrier_released, 1);
    pthread_mutex_lock(&barrier_mutex);
    released = 1;
    pthread_cond_broadcast(&barrier_changed);
    pthread_mutex_unlock(&barrier_mutex);
}

static int watch_open(const char *path)
{
    pthread_mutex_lock(&barrier_mutex);
    const int matches = watched_path[0] && strcmp(watched_path, path) == 0;
    pthread_mutex_unlock(&barrier_mutex);
    if (matches)
        atomic_fetch_add(&counters[FaultFileOpens], 1);
    return matches;
}

FILE *fopen(const char *path, const char *mode)
{
    FILE *(*real_open)(const char *, const char *) = required_symbol("fopen");
    const int watched = watch_open(path);
    FILE *stream = real_open(path, mode);
    if (watched && stream)
        atomic_store(&watched_stream, stream);
    return stream;
}

FILE *fopen64(const char *path, const char *mode)
{
    FILE *(*real_open)(const char *, const char *) = required_symbol("fopen64");
    const int watched = watch_open(path);
    FILE *stream = real_open(path, mode);
    if (watched && stream)
        atomic_store(&watched_stream, stream);
    return stream;
}

/* libmpv 0.42+ opens the same screenshot destination with O_CLOEXEC and
 * then calls fdopen on that thread. Count the open before libc (a FIFO
 * may block there), and associate its stream with the existing write gate. */
static int watch_descriptor_open(const char *symbol, const char *path, int oflag, va_list args)
{
    int (*real_open)(const char *, int, ...) = required_symbol(symbol);
    const int watched = (oflag & O_ACCMODE) != O_RDONLY && watch_open(path);
    const int fd = (oflag & O_CREAT) || ((oflag & O_TMPFILE) == O_TMPFILE)
        ? real_open(path, oflag, va_arg(args, mode_t)) : real_open(path, oflag);
    if (watched || fd == watched_fd)
        watched_fd = watched ? fd : -1;
    return fd;
}

int open(const char *path, int oflag, ...)
{
    va_list args;
    va_start(args, oflag);
    const int fd = watch_descriptor_open("open", path, oflag, args);
    va_end(args);
    return fd;
}

int open64(const char *path, int oflag, ...)
{
    va_list args;
    va_start(args, oflag);
    const int fd = watch_descriptor_open("open64", path, oflag, args);
    va_end(args);
    return fd;
}

FILE *fdopen(int fd, const char *mode)
{
    FILE *(*real_open)(int, const char *) = required_symbol("fdopen");
    FILE *stream = real_open(fd, mode);
    if (fd >= 0 && fd == watched_fd) {
        watched_fd = -1;
        if (stream)
            atomic_store(&watched_stream, stream);
    }
    return stream;
}

size_t fwrite(const void *data, size_t size, size_t count, FILE *stream)
{
    size_t (*real_write)(const void *, size_t, size_t, FILE *) = required_symbol("fwrite");
    const int watched = stream == atomic_load(&watched_stream);
    if (watched) {
        if (atomic_load(&flags) & FaultFileBarrier)
            await_release(FaultFileWrites, -1);
        else
            atomic_fetch_add(&counters[FaultFileWrites], 1);
    }
    const size_t result = real_write(data, size, count, stream);
    if (watched && result == count)
        atomic_fetch_add(&counters[FaultFileWritesCompleted], 1);
    return result;
}

int fclose(FILE *stream)
{
    int (*real_close)(FILE *) = required_symbol("fclose");
    FILE *expected = stream;
    atomic_compare_exchange_strong(&watched_stream, &expected, NULL);
    return real_close(stream);
}

static void tls_destructor(void *value)
{
    if (value && (atomic_load(&flags) & FaultTlsBarrier))
        await_release(FaultTlsEntered, FaultTlsCompleted);
}

static void create_tls_key(void)
{
    tls_error = pthread_key_create(&tls_key, tls_destructor);
}

int mpvqml_fault_seed_tls(void)
{
    int error = pthread_once(&tls_once, create_tls_key);
    if (error || tls_error)
        return error ? error : tls_error;
    return pthread_setspecific(tls_key, &tls_key);
}

mpv_handle *mpv_create(void)
{
    mpv_handle *(*real_create)(void) = required_symbol("mpv_create");
    atomic_fetch_add(&counters[FaultCreates], 1);
    if (atomic_load(&flags) & FaultCreate)
        return NULL;
    return real_create();
}

int mpv_set_option_string(mpv_handle *handle, const char *name, const char *value)
{
    int (*real_set)(mpv_handle *, const char *, const char *) = required_symbol("mpv_set_option_string");
    const int result = real_set(handle, name, value);
    const int mode = atomic_load(&flags);
    if (!(mode & (FaultCaptureWithoutLua | FaultCaptureScriptOptions)))
        return result;
    static const char *const script_options[] = {
        "osc", "ytdl", "load-stats-overlay", "load-osd-console", "load-auto-profiles",
        "load-select", "load-positioning", "load-commands", "load-context-menu"
    };
    for (size_t i = 0; i < sizeof(script_options) / sizeof(*script_options); ++i) {
        if (strcmp(name, script_options[i]) == 0 && strcmp(value, "no") == 0) {
            if (result >= 0 || result == MPV_ERROR_OPTION_NOT_FOUND)
                atomic_fetch_or(&counters[FaultCaptureScriptDisables], 1L << i);
            if (mode & FaultCaptureWithoutLua)
                return MPV_ERROR_OPTION_NOT_FOUND;
            break;
        }
    }
    return result;
}

int mpv_initialize(mpv_handle *handle)
{
    int (*real_initialize)(mpv_handle *) = required_symbol("mpv_initialize");
    atomic_fetch_add(&counters[FaultInitializes], 1);
    if (atomic_load(&flags) & FaultInitializeBarrier)
        await_release(FaultInitializeEntered, -1);
    if (atomic_load(&flags) & FaultInitialize)
        return MPV_ERROR_INVALID_PARAMETER;
    return real_initialize(handle);
}

void mpv_destroy(mpv_handle *handle)
{
    void (*real_destroy)(mpv_handle *) = required_symbol("mpv_destroy");
    atomic_fetch_add(&counters[FaultCandidateDestroys], 1);
    atomic_store(&last_destroyed_handle, (uintptr_t)handle);
    real_destroy(handle);
}

mpv_handle *mpv_create_client(mpv_handle *core, const char *name)
{
    mpv_handle *(*real_create)(mpv_handle *, const char *) = required_symbol("mpv_create_client");
    mpv_handle *client = real_create(core, name);
    if (client) {
        atomic_store(&latest_helper_handle, (uintptr_t)client);
        atomic_fetch_add(&counters[FaultHelperClients], 1);
        if ((uintptr_t)client == atomic_load(&last_destroyed_handle))
            atomic_fetch_add(&counters[FaultHelperAddressReuses], 1);
    }
    return client;
}

/* One capture per event-sequence child. Delaying real submission proves the
 * inserted restart cannot possibly represent the new frame. */
static _Thread_local char seek_position[64];
static _Thread_local uint64_t seek_token;
static _Thread_local int fake_events;

int mpv_command_async(mpv_handle *handle, uint64_t token, const char **args)
{
    int (*real_command)(mpv_handle *, uint64_t, const char **) = required_symbol("mpv_command_async");
    if ((atomic_load(&flags) & FaultCaptureEvents) && strcmp(args[0], "seek") == 0) {
        if (strlen(args[1]) >= sizeof(seek_position) || strcmp(args[2], "absolute+exact"))
            _exit(93);
        strcpy(seek_position, args[1]);
        seek_token = token;
        fake_events = 2;
        return 0;
    }
    return real_command(handle, token, args);
}

mpv_event *mpv_wait_event(mpv_handle *handle, double timeout)
{
    mpv_event *(*real_wait)(mpv_handle *, double) = required_symbol("mpv_wait_event");
    static _Thread_local mpv_event *held_reply;
    if (held_reply) {
        mpv_event *reply = held_reply;
        held_reply = NULL;
        return reply;
    }
    if (seek_token) {
        static _Thread_local mpv_event stale;
        if (fake_events == 2) {
            --fake_events;
            stale = (mpv_event){.event_id = MPV_EVENT_PLAYBACK_RESTART};
            return &stale;
        }
        if (fake_events == 1) {
            --fake_events;
            stale = (mpv_event){.event_id = MPV_EVENT_COMMAND_REPLY, .error = MPV_ERROR_COMMAND,
                                .reply_userdata = UINT64_MAX};
            return &stale;
        }
        const char *command[] = {"seek", seek_position, "absolute+exact", NULL};
        int (*real_command)(mpv_handle *, uint64_t, const char **) = required_symbol("mpv_command_async");
        if (real_command(handle, seek_token, command) < 0)
            _exit(94);
        seek_token = 0;
        atomic_fetch_add(&counters[FaultCaptureSeekSubmitted], 1);
    }
    mpv_event *event = real_wait(handle, timeout);
    if (event->event_id == MPV_EVENT_GET_PROPERTY_REPLY &&
        (atomic_fetch_and(&flags, ~FaultPlaybackOverflow) & FaultPlaybackOverflow)) {
        static _Thread_local mpv_event overflow;
        held_reply = event;
        overflow = (mpv_event){.event_id = MPV_EVENT_QUEUE_OVERFLOW};
        return &overflow;
    }
    if ((atomic_load(&flags) & FaultCaptureEvents)
        && (event->event_id == MPV_EVENT_COMMAND_REPLY || event->event_id == MPV_EVENT_FILE_LOADED
            || event->event_id == MPV_EVENT_SEEK || event->event_id == MPV_EVENT_PLAYBACK_RESTART))
        fprintf(stderr, "CAPTURE_NATIVE_EVENT %s token=%llu error=%d\n",
                mpv_event_name(event->event_id), (unsigned long long)event->reply_userdata, event->error);
    if ((atomic_load(&flags) & FaultSynchronousWakeup)
        && (uintptr_t)handle == atomic_load(&latest_helper_handle)
        && event && event->event_id == MPV_EVENT_NONE)
        atomic_fetch_add(&counters[FaultHelperEmptyDrains], 1);
    return event;
}

int mpv_render_context_render(mpv_render_context *context, mpv_render_param *parameters)
{
    int (*real_render)(mpv_render_context *, mpv_render_param *) = required_symbol("mpv_render_context_render");
    const char *fault = getenv("MPVQML_TEST_CAPTURE_FAULT");
    const char *marker = getenv("MPVQML_TEST_CAPTURE_MARKER");
    if (fault && marker) {
        for (mpv_render_param *p = parameters; p->type; ++p) {
            if (p->type != MPV_RENDER_PARAM_SW_POINTER)
                continue;
            // Claim once across all processes, including a replacement helper.
            int fd = -1;
            if (!strcmp(fault, "hold")) {
                for (int n = 1; n <= 3 && fd < 0; ++n) {
                    char path[4096];
                    if (snprintf(path, sizeof(path), "%s.%d", marker, n) >= (int)sizeof(path))
                        break;
                    fd = open(path, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
                }
            } else {
                fd = open(marker, O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
            }
            if (fd >= 0) {
                dprintf(fd, "%ld\n", (long)getpid());
                close(fd);
                if (!strcmp(fault, "abort"))
                    abort();
                if (!strcmp(fault, "hang") || !strcmp(fault, "hold"))
                    for (;;)
                        pause();
            }
            break;
        }
    }
    if (atomic_load(&flags) & FaultCaptureBeforePublish) {
        for (mpv_render_param *p = parameters; p->type; ++p) {
            if (p->type == MPV_RENDER_PARAM_SW_POINTER) {
                await_release(FaultCaptureRenderEntered, -1);
                break;
            }
        }
    }
    return real_render(context, parameters);
}

int linkat(int olddir, const char *oldpath, int newdir, const char *newpath, int options)
{
    int (*real_link)(int, const char *, int, const char *, int) = required_symbol("linkat");
    if ((atomic_load(&flags) & FaultCapturePublish) && strcmp(newpath, "publish.png") == 0)
        await_release(FaultCapturePublishEntered, -1);
    return real_link(olddir, oldpath, newdir, newpath, options);
}

void mpv_terminate_destroy(mpv_handle *handle)
{
    void (*real_destroy)(mpv_handle *) = required_symbol("mpv_terminate_destroy");
    if (atomic_load(&flags) & FaultRetirementBarrier)
        await_release(FaultRetirementEntered, -1);
    else
        atomic_fetch_add(&counters[FaultRetirementEntered], 1);
    real_destroy(handle);
    atomic_fetch_add(&counters[FaultRetirementCompleted], 1);
}

int mpv_render_context_create(mpv_render_context **context, mpv_handle *handle,
                             mpv_render_param *parameters)
{
    int (*real_create)(mpv_render_context **, mpv_handle *, mpv_render_param *)
        = required_symbol("mpv_render_context_create");
    atomic_fetch_add(&counters[FaultRenderCreates], 1);
    if (atomic_load(&flags) & FaultRenderCreate)
        return MPV_ERROR_UNSUPPORTED;
    const int result = real_create(context, handle, parameters);
    if (result >= 0 && *context) {
        pthread_mutex_lock(&render_mutex);
        int index = 0;
        while (index < 32 && render_owners[index].context)
            ++index;
        if (index == 32)
            _exit(91); /* fixture cannot silently stop observing ownership */
        render_owners[index].context = *context;
        render_owners[index].thread = pthread_self();
        render_owners[index].registered = 0;
        atomic_fetch_add(&counters[FaultRenderLive], 1);
        pthread_mutex_unlock(&render_mutex);
    }
    return result;
}

void mpv_render_context_set_update_callback(mpv_render_context *context,
                                          mpv_render_update_fn callback, void *opaque)
{
    void (*real_register)(mpv_render_context *, mpv_render_update_fn, void *)
        = required_symbol("mpv_render_context_set_update_callback");
    real_register(context, callback, opaque); /* unregister is a native barrier */
    pthread_mutex_lock(&render_mutex);
    for (int index = 0; index < 32; ++index)
        if (render_owners[index].context == context)
            render_owners[index].registered = callback != NULL;
    pthread_mutex_unlock(&render_mutex);
}

void mpv_render_context_free(mpv_render_context *context)
{
    void (*real_free)(mpv_render_context *) = required_symbol("mpv_render_context_free");
    pthread_mutex_lock(&render_mutex);
    int index = 0;
    while (index < 32 && render_owners[index].context != context)
        ++index;
    if (index == 32)
        _exit(92);
    if (!pthread_equal(render_owners[index].thread, pthread_self()))
        atomic_fetch_add(&counters[FaultRenderWrongThread], 1);
    if (render_owners[index].registered)
        atomic_fetch_add(&counters[FaultRenderFreeWithCallback], 1);
    /* The allocation can be reused as soon as native free releases it. */
    render_owners[index].context = NULL;
    pthread_mutex_unlock(&render_mutex);
    real_free(context);
    atomic_fetch_sub(&counters[FaultRenderLive], 1);
    atomic_fetch_add(&counters[FaultRenderFrees], 1);
}

void mpv_set_wakeup_callback(mpv_handle *handle, void (*callback)(void *), void *context)
{
    void (*real_register)(mpv_handle *, void (*)(void *), void *)
        = required_symbol("mpv_set_wakeup_callback");
    if (callback && (atomic_load(&flags) & FaultSynchronousWakeup)) {
        atomic_fetch_add(&counters[FaultSynchronousRegistrations], 1);
        callback(context);
    }
    real_register(handle, callback, context);
}

struct BootstrapStart {
    void *(*function)(void *);
    void *argument;
};

static void *bootstrap_start(void *argument)
{
    const struct BootstrapStart start = *(struct BootstrapStart *)argument;
    free(argument);
    void *result = start.function(start.argument);
    atomic_fetch_add(&counters[FaultBootstrapThreadsFinished], 1);
    return result;
}

static void *late_capture_worker(void *argument)
{
    const struct BootstrapStart start = *(struct BootstrapStart *)argument;
    free(argument);
    struct timespec delay = {7, 200000000};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
        ;
    return start.function(start.argument);
}

int pthread_create(pthread_t *thread, const pthread_attr_t *attributes,
                   void *(*function)(void *), void *argument)
{
    int (*real_create)(pthread_t *, const pthread_attr_t *,
                       void *(*)(void *), void *) = required_symbol("pthread_create");
    if (!atomic_load(&armed))
        return real_create(thread, attributes, function, argument);
    const long attempt = atomic_fetch_add(&counters[FaultThreadAttempts], 1) + 1;
    if (attempt == atomic_load(&failure_thread)) {
        atomic_fetch_add(&counters[FaultThreadFailures], 1);
        return EAGAIN;
    }
    /* The first two armed threads are the production retirement bootstrap. */
    const int late_capture = attempt == 3 && (atomic_load(&flags) & FaultCaptureLateWorker);
    if (attempt <= 2 || late_capture) {
        struct BootstrapStart *start = malloc(sizeof(*start));
        if (!start)
            return ENOMEM;
        *start = (struct BootstrapStart){function, argument};
        int error = real_create(thread, attributes, late_capture ? late_capture_worker : bootstrap_start, start);
        if (error)
            free(start);
        return error;
    }
    return real_create(thread, attributes, function, argument);
}
