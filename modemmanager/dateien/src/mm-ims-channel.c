/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Version 1 of the channel to a service for voice over IMS.
 *
 * The directory belongs to the package of the service (root:imsd 2750), the
 * sockets in it have the name of the kind and the number of the SIM slot. They
 * are SOCK_SEQPACKET, one message in each packet, at most 4096 bytes of
 * printable ASCII:
 *
 *   <magic> <version> <type> <slot> <generation>
 *   key=value
 *
 * Both sides begin with "hello"; from here "refuse" with a reason can come
 * instead. The other messages are those of the kind.
 *
 * The number of a generation is the time of its begin (CLOCK_BOOTTIME in ms);
 * hello and refuse have 0. An unknown key is passed over. Anything else that
 * is not as above closes the connection.
 *
 * Only the type of a message gets into the log.
 */

#include <config.h>

#include <errno.h>
#include <pwd.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <glib-unix.h>
#include <glib/gstdio.h>

#include <ModemManager.h>
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>

#include "mm-context.h"
#include "mm-ims-channel.h"
#include "mm-log-object.h"

#define CHANNEL_VERSION 1
#define DIRECTORY     "/run/imsd-modem"
#define ACCOUNT       "imsd"
#define MAX_MESSAGE   4096
#define HELLO_TIMEOUT 5 /* seconds */

struct _MMImsChannel {
    const MMImsChannelKind *kind;
    guint                   slot;
    gpointer                log_object; /* not a reference */
    gpointer                user_data;

    gchar                  *path;
    uid_t                   peer;
    gint                    listen_fd;
    guint                   listen_id;
    gint                    fd;
    guint                   fd_id;
    guint                   hello_id;
    gboolean                greeted;
    gboolean                last_words;
    gboolean                closing;    /* the last words are read, nothing can be sent */
    gint64                  generation; /* 0: none */
};

/*****************************************************************************/

static gchar *
channel_directory (void)
{
    const gchar *root = mm_context_get_test_ims_root ();

    return root ? g_build_filename (root, DIRECTORY, NULL) : g_strdup (DIRECTORY);
}

static gboolean
find_peer (uid_t *uid)
{
    g_autofree gchar *directory = channel_directory ();
    struct passwd    *account;
    struct stat       st;

    if (g_stat (directory, &st) < 0 || !S_ISDIR (st.st_mode))
        return FALSE;
    /* the tests have no accounts */
    if (mm_context_get_test_ims_root ()) {
        *uid = st.st_uid;
        return TRUE;
    }
    account = getpwnam (ACCOUNT);
    if (!account)
        return FALSE;
    *uid = account->pw_uid;
    return TRUE;
}

gboolean
mm_ims_channel_available (void)
{
    uid_t uid;

    return find_peer (&uid);
}

gboolean
mm_ims_channel_is_connected (MMImsChannel *self)
{
    return self->fd >= 0 && self->greeted && !self->closing;
}

/*****************************************************************************/
/* Connection */

static void read_last_words (MMImsChannel *self);

static void
disconnect (MMImsChannel *self)
{
    gboolean greeted = self->greeted;

    if (self->closing)
        return;
    if (self->hello_id) {
        g_source_remove (self->hello_id);
        self->hello_id = 0;
    }
    if (self->fd_id) {
        g_source_remove (self->fd_id);
        self->fd_id = 0;
    }
    if (self->fd < 0)
        return;
    if (self->last_words) {
        self->closing = TRUE;
        shutdown (self->fd, SHUT_RDWR);
        read_last_words (self);
        self->closing = FALSE;
        self->last_words = FALSE;
    }
    close (self->fd);
    self->fd = -1;
    self->greeted = FALSE;
    if (greeted)
        self->kind->disconnected (self->user_data);
}

static void
fail (MMImsChannel *self,
      const gchar          *why)
{
    mm_obj_warn (self->log_object, "channel to the %s: %s, closed", self->kind->service, why);
    disconnect (self);
}

static void
message_header (GString     *text,
                const gchar *magic,
                const gchar *type,
                guint        slot,
                gint64       generation)
{
    g_string_append_printf (text, "%s %d %s %u %" G_GINT64_FORMAT "\n", magic, CHANNEL_VERSION, type, slot, generation);
}

/* Clears the text */
static void
send_text (MMImsChannel *self,
           gint                  fd,
           GString              *text)
{
    gssize sent = 0;

    if (text->len > MAX_MESSAGE)
        errno = EMSGSIZE;
    if (fd >= 0)
        sent = (text->len > MAX_MESSAGE) ? -1 : send (fd, text->str, text->len, MSG_NOSIGNAL | MSG_DONTWAIT);
    explicit_bzero (text->str, text->allocated_len);
    g_string_free (text, TRUE);
    /* a service that does not read its messages gets no more of them */
    if (sent < 0 && fd == self->fd)
        fail (self, g_strerror (errno));
}

static GString *
message_new (MMImsChannel *self,
             const gchar          *type,
             gint64                generation)
{
    /* no reallocation: it would leave copies */
    GString *text = g_string_sized_new (MAX_MESSAGE);

    message_header (text, self->kind->magic, type, self->slot, generation);
    return text;
}

static void
send_refuse (MMImsChannel *self,
             gint                  fd,
             const gchar          *reason)
{
    GString *text = message_new (self, "refuse", 0);

    g_string_append_printf (text, "reason=%s\n", reason);
    send (fd, text->str, text->len, MSG_NOSIGNAL | MSG_DONTWAIT);
    g_string_free (text, TRUE);
}

/*****************************************************************************/
/* Messages */

static gboolean
parse_number (const gchar *str,
              gint64      *value)
{
    gsize len = str ? strspn (str, "0123456789") : 0;

    if (len < 1 || len > 18 || str[len])
        return FALSE;
    *value = g_ascii_strtoll (str, NULL, 10);
    return TRUE;
}

const gchar *
mm_ims_message_get (const MMImsMessage *m,
                    const gchar        *key)
{
    guint i;

    for (i = 0; i < m->n; i++)
        if (g_str_equal (m->keys[i], key))
            return m->values[i];
    return NULL;
}

gboolean
mm_ims_message_get_number (const MMImsMessage *m,
                           const gchar        *key,
                           gint64             *value)
{
    return parse_number (mm_ims_message_get (m, key), value);
}

static gboolean
is_hex (const gchar *str,
        gsize        digits)
{
    return str && strlen (str) == digits && strspn (str, "0123456789abcdefABCDEF") == digits;
}

gboolean
mm_ims_message_get_aka (const MMImsMessage  *m,
                        guint64             *id,
                        const gchar        **app,
                        const gchar        **rand,
                        const gchar        **autn)
{
    gint64 number = 0;

    *app = mm_ims_message_get (m, "app");
    *rand = mm_ims_message_get (m, "rand");
    *autn = mm_ims_message_get (m, "autn");
    if (!mm_ims_message_get_number (m, "id", &number) || !number ||
        !*app || (!g_str_equal (*app, "usim") && !g_str_equal (*app, "isim")) ||
        !is_hex (*rand, 32) || !is_hex (*autn, 32))
        return FALSE;
    *id = (guint64) number;
    return TRUE;
}

typedef enum {
    PARSED,
    PARSE_MALFORMED,
    PARSE_OTHER_VERSION
} ParseResult;

/* Cuts the text into pieces */
static ParseResult
parse (MMImsChannel *self,
       gchar                *text,
       gsize                 len,
       MMImsMessage              *m)
{
    gchar  *head[5] = { NULL };
    gchar  *p;
    gchar  *next;
    gint64  value;
    guint   n = 0;
    gsize   i;

    memset (m, 0, sizeof (*m));
    if (len < 1 || text[len - 1] != '\n')
        return PARSE_MALFORMED;
    for (i = 0; i < len; i++)
        if (text[i] != '\n' && !g_ascii_isprint (text[i]))
            return PARSE_MALFORMED;

    text[len - 1] = '\0';
    next = strchr (text, '\n');
    if (next)
        *next++ = '\0';
    for (p = text; p; n++) {
        if (n == G_N_ELEMENTS (head)) {
            n++;
            break;
        }
        head[n] = p;
        if ((p = strchr (p, ' ')))
            *p++ = '\0';
    }
    if (n < 2 || !g_str_equal (head[0], self->kind->magic) || !parse_number (head[1], &value))
        return PARSE_MALFORMED;
    /* the rest of another version is not looked at */
    if (value != CHANNEL_VERSION)
        return PARSE_OTHER_VERSION;
    if (n != 5 || !head[2][0] || !parse_number (head[3], &value) || value != self->slot ||
        !parse_number (head[4], &m->generation))
        return PARSE_MALFORMED;
    m->type = head[2];

    while (next) {
        gchar *eq;

        p = next;
        if ((next = strchr (p, '\n')))
            *next++ = '\0';
        eq = strchr (p, '=');
        if (!eq || eq == p || m->n == MM_IMS_CHANNEL_MAX_FIELDS)
            return PARSE_MALFORMED;
        *eq = '\0';
        if (mm_ims_message_get (m, p))
            return PARSE_MALFORMED;
        m->keys[m->n] = p;
        m->values[m->n++] = eq + 1;
    }
    return PARSED;
}

/* NULL: fine, else what is wrong. Nothing here may be used after an event: it can close the channel. */
static const gchar *
take_message (MMImsChannel       *self,
              const MMImsMessage *m)
{
    GString *text;

    if (self->greeted)
        return self->kind->message (m, m->generation && m->generation == self->generation, self->user_data);
    if (!g_str_equal (m->type, "hello") || m->generation)
        return "no hello";
    g_source_remove (self->hello_id);
    self->hello_id = 0;
    self->greeted = TRUE;
    text = message_new (self, "hello", 0);
    if (self->kind->hello)
        g_string_append (text, self->kind->hello);
    send_text (self, self->fd, text);
    if (self->fd >= 0) {
        mm_obj_info (self->log_object, "the %s is connected", self->kind->service);
        self->kind->connected (m, self->user_data);
    }
    return NULL;
}

static void
read_last_words (MMImsChannel *self)
{
    gchar   text[MAX_MESSAGE + 1];
    gssize  len;
    MMImsMessage m;

    while ((len = recv (self->fd, text, sizeof (text), MSG_DONTWAIT)) > 0) {
        if (len <= MAX_MESSAGE && parse (self, text, (gsize) len, &m) == PARSED && self->kind->last_word)
            self->kind->last_word (&m, self->user_data);
        explicit_bzero (text, sizeof (text));
    }
}

static gboolean
data_cb (gint          fd,
         GIOCondition  condition,
         gpointer      user_data)
{
    MMImsChannel *self = user_data;
    gchar                 text[MAX_MESSAGE + 1];
    gssize                len;
    MMImsMessage               m;
    ParseResult           result;
    const gchar          *wrong = NULL;

    len = recv (fd, text, sizeof (text), MSG_DONTWAIT);
    if (len < 0 && (errno == EAGAIN || errno == EINTR))
        return G_SOURCE_CONTINUE;
    if (len <= 0) {
        if (self->greeted)
            mm_obj_info (self->log_object, "the %s has gone", self->kind->service);
        disconnect (self);
        return G_SOURCE_CONTINUE; /* the source has been removed */
    }

    result = (len > MAX_MESSAGE) ? PARSE_MALFORMED : parse (self, text, (gsize) len, &m);
    if (result == PARSED) {
        mm_obj_dbg (self->log_object, "%s: %s", self->kind->service, m.type);
        wrong = take_message (self, &m);
    } else if (result == PARSE_MALFORMED)
        wrong = "a message that cannot be read";
    explicit_bzero (text, sizeof (text));
    if (wrong)
        fail (self, wrong);
    else if (result == PARSE_OTHER_VERSION) {
        mm_obj_warn (self->log_object, "the %s speaks another version of the channel than %d",
                     self->kind->service, CHANNEL_VERSION);
        send_refuse (self, self->fd, "version-mismatch");
        disconnect (self);
        self->kind->version_differs (self->user_data);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean
hello_timeout_cb (MMImsChannel *self)
{
    self->hello_id = 0;
    fail (self, "no hello");
    return G_SOURCE_REMOVE;
}

static gboolean
connection_cb (gint          listen_fd,
               GIOCondition  condition,
               gpointer      user_data)
{
    MMImsChannel *self = user_data;
    struct ucred          who;
    socklen_t             len = sizeof (who);
    gint                  fd;

    fd = accept4 (listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
        return G_SOURCE_CONTINUE;
    if (getsockopt (fd, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 || who.uid != self->peer) {
        mm_obj_warn (self->log_object, "channel to the %s: another account wanted it", self->kind->service);
        close (fd);
        return G_SOURCE_CONTINUE;
    }
    if (self->fd >= 0) {
        mm_obj_warn (self->log_object, "channel to the %s: in use, a second one refused", self->kind->service);
        send_refuse (self, fd, "busy");
        close (fd);
        return G_SOURCE_CONTINUE;
    }
    self->fd = fd;
    self->fd_id = g_unix_fd_add (fd, G_IO_IN | G_IO_HUP | G_IO_ERR, data_cb, self);
    self->hello_id = g_timeout_add_seconds (HELLO_TIMEOUT, (GSourceFunc) hello_timeout_cb, self);
    return G_SOURCE_CONTINUE;
}

/*****************************************************************************/

gboolean
mm_ims_channel_open (MMImsChannel  *self,
                               GError               **error)
{
    g_autofree gchar   *directory = channel_directory ();
    g_autofree gchar   *path = NULL;
    g_autofree gchar   *new_path = NULL;
    struct sockaddr_un  addr = { .sun_family = AF_UNIX };
    gint                fd;

    if (self->listen_fd >= 0)
        return TRUE;
    if (!find_peer (&self->peer)) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "the %s is not installed", self->kind->service);
        return FALSE;
    }
    path = g_strdup_printf ("%s/%s%u", directory, self->kind->socket, self->slot);
    new_path = g_strdup_printf ("%s.new", path);
    if (strlen (new_path) >= sizeof (addr.sun_path)) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "path too long");
        return FALSE;
    }
    strcpy (addr.sun_path, new_path);

    /* The group comes from the directory (setgid). The socket gets its name when it is ready: the service looks for a
     * new one and tries it at once. */
    fd = socket (AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink (new_path);
    if (fd < 0 ||
        bind (fd, (struct sockaddr *) &addr, sizeof (addr)) < 0 ||
        chmod (new_path, 0660) < 0 ||
        listen (fd, 1) < 0 ||
        rename (new_path, path) < 0) {
        g_set_error (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "%s", g_strerror (errno));
        if (fd >= 0)
            close (fd);
        unlink (new_path);
        return FALSE;
    }
    self->path = g_steal_pointer (&path);
    self->listen_fd = fd;
    self->listen_id = g_unix_fd_add (fd, G_IO_IN, connection_cb, self);
    return TRUE;
}

void
mm_ims_channel_close (MMImsChannel *self)
{
    if (self->listen_fd >= 0) {
        g_source_remove (self->listen_id);
        close (self->listen_fd);
        self->listen_fd = -1;
        unlink (self->path);
        g_clear_pointer (&self->path, g_free);
    }
    disconnect (self);
}

MMImsChannel *
mm_ims_channel_new (const MMImsChannelKind *kind,
                    guint                   slot,
                    gpointer                log_object,
                    gpointer                user_data)
{
    MMImsChannel *self = g_new0 (MMImsChannel, 1);

    self->slot = slot;
    self->log_object = log_object;
    self->kind = kind;
    self->user_data = user_data;
    self->listen_fd = -1;
    self->fd = -1;
    return self;
}

void
mm_ims_channel_free (MMImsChannel *self)
{
    mm_ims_channel_close (self);
    g_free (self);
}

/*****************************************************************************/
/* Generation and messages to the service */

void
mm_ims_channel_begin_generation (MMImsChannel *self)
{
    /* of all slots, and also of a modem object that was here before */
    static gint64   last;
    struct timespec now;

    clock_gettime (CLOCK_BOOTTIME, &now);
    last = MAX (last + 1, (gint64) now.tv_sec * 1000 + now.tv_nsec / 1000000);
    self->generation = last;
}

void
mm_ims_channel_end_generation (MMImsChannel *self)
{
    self->generation = 0;
}

void
mm_ims_channel_keep_last_words (MMImsChannel *self)
{
    self->last_words = TRUE;
}

void
mm_ims_channel_drop (MMImsChannel *self)
{
    disconnect (self);
}

GString *
mm_ims_channel_message (MMImsChannel *self,
                        const gchar  *type)
{
    if (!mm_ims_channel_is_connected (self) || !self->generation)
        return NULL;
    return message_new (self, type, self->generation);
}

void
mm_ims_channel_send (MMImsChannel *self,
                     GString      *text)
{
    send_text (self, self->fd, text);
}

void
mm_ims_channel_send_aka (MMImsChannel *self,
                         guint64       id,
                         const gchar  *result,
                         const gchar  *res,
                         const gchar  *ck,
                         const gchar  *ik,
                         const gchar  *auts)
{
    GString *text = mm_ims_channel_message (self, "aka-result");

    if (!text)
        return;
    mm_obj_dbg (self->log_object, "answer of the SIM card to the challenge of the network: %s", result);
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\nresult=%s\n", id, result);
    /* appended, not printed: printf has a buffer of its own */
    if (g_str_equal (result, "ok")) {
        g_string_append (text, "res=");
        g_string_append (text, res);
        g_string_append (text, "\nck=");
        g_string_append (text, ck);
        g_string_append (text, "\nik=");
        g_string_append (text, ik);
        g_string_append (text, "\n");
    } else if (g_str_equal (result, "sync")) {
        g_string_append (text, "auts=");
        g_string_append (text, auts);
        g_string_append (text, "\n");
    }
    mm_ims_channel_send (self, text);
}
