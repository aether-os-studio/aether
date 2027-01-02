#include "gdbus-aether-stream.h"
#include "gcancellable.h"
#include "gioerror.h"
#include "ginputstream.h"
#include "goutputstream.h"
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <dbus/dbus-aether.h>

typedef struct {
    gatomicrefcount refs;
    struct dbus_aether_stream *stream;
} Connection;

typedef struct {
    GInputStream parent;
    Connection *connection;
} AetherInput;

typedef GInputStreamClass AetherInputClass;
static GType aether_input_get_type(void);
G_DEFINE_TYPE(AetherInput, aether_input, G_TYPE_INPUT_STREAM)

typedef struct {
    GOutputStream parent;
    Connection *connection;
} AetherOutput;

typedef GOutputStreamClass AetherOutputClass;
static GType aether_output_get_type(void);
G_DEFINE_TYPE(AetherOutput, aether_output, G_TYPE_OUTPUT_STREAM)

typedef struct {
    GIOStream parent;
    Connection *connection;
    AetherInput *input;
    AetherOutput *output;
} AetherStream;

typedef GIOStreamClass AetherStreamClass;
static GType aether_stream_get_type(void);
G_DEFINE_TYPE(AetherStream, aether_stream, G_TYPE_IO_STREAM)

static Connection *connection_ref(Connection *connection) {
    g_atomic_ref_count_inc(&connection->refs);
    return connection;
}

static void connection_unref(Connection *connection) {
    if (g_atomic_ref_count_dec(&connection->refs)) {
        dbus_aether_stream_free(connection->stream);
        g_free(connection);
    }
}

static void set_stream_error(GError **error, int status) {
    GIOErrorEnum code = G_IO_ERROR_FAILED;
    switch (status) {
    case AETHER_CLOSED:
        code = G_IO_ERROR_CLOSED;
        break;
    case AETHER_DENIED:
        code = G_IO_ERROR_PERMISSION_DENIED;
        break;
    case AETHER_INVALID:
        code = G_IO_ERROR_INVALID_ARGUMENT;
        break;
    case AETHER_NOT_FOUND:
        code = G_IO_ERROR_NOT_FOUND;
        break;
    case AETHER_TIMED_OUT:
        code = G_IO_ERROR_TIMED_OUT;
        break;
    }
    g_set_error(error, G_IO_ERROR, code, "Aether D-Bus stream error (%d)",
                status);
}

static void cancel_wait(GCancellable *cancellable, gpointer data) {
    (void)cancellable;
    _Atomic uint32_t *word = data;
    atomic_store_explicit(word, 1, memory_order_release);
    (void)aether_futex_wake((const uint32_t *)word, UINT32_MAX);
}

static gssize transfer(Connection *connection, gboolean writing, gpointer input,
                       gconstpointer output, gsize size,
                       GCancellable *cancellable, GError **error) {
    _Atomic uint32_t cancelled = 0;
    const struct aether_futex_wait interrupt = {.address =
                                                    (uintptr_t)&cancelled};
    gulong handler =
        cancellable
            ? g_cancellable_connect(cancellable, G_CALLBACK(cancel_wait),
                                    &cancelled, NULL)
            : 0;
    int64_t status = AETHER_INTERRUPTED;
    while (!g_cancellable_is_cancelled(cancellable)) {
        status =
            writing ? dbus_aether_stream_write(connection->stream, output, size)
                    : dbus_aether_stream_read(connection->stream, input, size);
        if (status != AETHER_BUSY)
            break;
        status = dbus_aether_stream_wait(connection->stream, writing,
                                         cancellable ? &interrupt : NULL,
                                         AETHER_WAIT_FOREVER);
        if (status && status != AETHER_INTERRUPTED)
            break;
        status = AETHER_INTERRUPTED;
    }
    if (handler)
        g_cancellable_disconnect(cancellable, handler);
    if (status >= 0)
        return status;
    if (!g_cancellable_set_error_if_cancelled(cancellable, error))
        set_stream_error(error, (int)status);
    return -1;
}

static gssize input_read(GInputStream *stream, void *buffer, gsize size,
                         GCancellable *cancellable, GError **error) {
    return transfer(((AetherInput *)stream)->connection, FALSE, buffer, NULL,
                    size, cancellable, error);
}

static void input_finalize(GObject *object) {
    connection_unref(((AetherInput *)object)->connection);
    G_OBJECT_CLASS(aether_input_parent_class)->finalize(object);
}

static void aether_input_init(AetherInput *input) { (void)input; }

static void aether_input_class_init(AetherInputClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = input_finalize;
    klass->read_fn = input_read;
}

static gssize output_write(GOutputStream *stream, const void *buffer,
                           gsize size, GCancellable *cancellable,
                           GError **error) {
    return transfer(((AetherOutput *)stream)->connection, TRUE, NULL, buffer,
                    size, cancellable, error);
}

static void output_finalize(GObject *object) {
    connection_unref(((AetherOutput *)object)->connection);
    G_OBJECT_CLASS(aether_output_parent_class)->finalize(object);
}

static void aether_output_init(AetherOutput *output) { (void)output; }

static void aether_output_class_init(AetherOutputClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = output_finalize;
    klass->write_fn = output_write;
}

static GInputStream *stream_input(GIOStream *stream) {
    return G_INPUT_STREAM(((AetherStream *)stream)->input);
}

static GOutputStream *stream_output(GIOStream *stream) {
    return G_OUTPUT_STREAM(((AetherStream *)stream)->output);
}

static gboolean stream_close(GIOStream *stream, GCancellable *cancellable,
                             GError **error) {
    dbus_aether_stream_close(((AetherStream *)stream)->connection->stream);
    return G_IO_STREAM_CLASS(aether_stream_parent_class)
        ->close_fn(stream, cancellable, error);
}

static void stream_finalize(GObject *object) {
    AetherStream *stream = (AetherStream *)object;
    g_clear_object(&stream->input);
    g_clear_object(&stream->output);
    connection_unref(stream->connection);
    G_OBJECT_CLASS(aether_stream_parent_class)->finalize(object);
}

static void aether_stream_init(AetherStream *stream) { (void)stream; }

static void aether_stream_class_init(AetherStreamClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = stream_finalize;
    klass->get_input_stream = stream_input;
    klass->get_output_stream = stream_output;
    klass->close_fn = stream_close;
}

gboolean _g_dbus_aether_stream_is_native(GIOStream *stream) {
    return G_TYPE_CHECK_INSTANCE_TYPE(stream, aether_stream_get_type());
}

GIOStream *_g_dbus_aether_stream_connect(const gchar *name,
                                         GCancellable *cancellable,
                                         GError **error) {
    if (g_cancellable_set_error_if_cancelled(cancellable, error))
        return NULL;
    struct dbus_aether_stream *native = NULL;
    int status = dbus_aether_stream_open(name, &native);
    if (g_cancellable_set_error_if_cancelled(cancellable, error)) {
        dbus_aether_stream_free(native);
        return NULL;
    }
    if (status) {
        set_stream_error(error, status);
        return NULL;
    }
    Connection *connection = g_new0(Connection, 1);
    g_atomic_ref_count_init(&connection->refs);
    connection->stream = native;
    AetherStream *stream = g_object_new(aether_stream_get_type(), NULL);
    stream->connection = connection;
    stream->input = g_object_new(aether_input_get_type(), NULL);
    stream->input->connection = connection_ref(connection);
    stream->output = g_object_new(aether_output_get_type(), NULL);
    stream->output->connection = connection_ref(connection);
    return G_IO_STREAM(stream);
}
