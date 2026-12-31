/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Version 1 of the channel to the IMS service.
 *
 * The directory belongs to the package of the service (root:imsd 2750), the
 * sockets in it are named after the SIM slot. They are SOCK_SEQPACKET, one
 * message in each packet, at most 4096 bytes of printable ASCII:
 *
 *   imsd-modem <version> <type> <slot> <generation>
 *   key=value
 *
 *   from the service  hello
 *                     aka         id app=usim|isim rand autn
 *                     net         id
 *                     status      registration voice reason until
 *                     stopped
 *   to the service    hello
 *                     refuse      reason
 *                     session     imsi mcc mnc [imei] app dev address pcscf
 *                                 [emergency] service [ebi]
 *                     net         id service [ebi] [voice-ebi]
 *                     aka-result  id result [res ck ik | auts]
 *                     stop        reason network limit
 *
 * Calls are an extension: a side that has it says calls=1 in its hello, and
 * these messages go out only when both did. One that does not know the key
 * passes over it, and everything is as without calls.
 *
 *   from the service  calls       ready=yes|no
 *                     call        call state [leg] [number] [reason retry]
 *                     done        id ok=yes|no
 *   to the service    dial        call number
 *                     accept      call
 *                     hangup      call [reason=busy|other-way]
 *                     switch      id [from] [to] end=yes|no
 *                     dtmf        id call digits
 *
 *   state  leg       ATD is to be given to the modem now
 *          dialing   the INVITE goes out next
 *          ringing
 *          incoming  leg=yes: the modem reports this call, too
 *          active    for an incoming call before its 200 OK goes out; also
 *                    when it is off hold again
 *          held
 *          moved     goes on circuit switched
 *          ended     retry=cs: the network has no such call, it can be made
 *                    circuit switched
 *
 * A call the modem reports, too ("leg"), has its context and its sound there.
 * The client answers and ends it at the modem (ATA, AT+CHLD=1<id>), so there
 * is no accept, hangup or dtmf for it, but switch as for others. One
 * exception: hangup ends it for an emergency call, which cannot wait for the
 * reply of the modem. ebi and voice-ebi are the EPS bearer identities of the
 * bearer and of the dedicated one for the sound; no key: there is none.
 *
 * switch holds the call "from", or ends it, and only then answers or resumes
 * the call "to". The words about both come before its "done".
 *
 * What cannot be taken back is announced before it is done. So these words
 * count until the last one, also after the end of the generation, and are
 * read before a connection is closed from here: after shutdown() the service
 * cannot say any more, and does no more either.
 *
 * A generation stands for one card and one bearer, its number is the time of
 * its begin (CLOCK_BOOTTIME in ms); hello and refuse have 0. A message of
 * another generation is dropped, an unknown key passed over. Anything else
 * that is not as above closes the connection.
 *
 * Only the kind of a message gets into the log.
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
#include "mm-ims-channel-mtk-eccci.h"
#include "mm-log-object.h"

#define CHANNEL_VERSION 1
#define MAGIC         "imsd-modem"
#define DIRECTORY     "/run/imsd-modem"
#define ACCOUNT       "imsd"
#define MAX_MESSAGE   4096
#define MAX_FIELDS    32
#define CALLS_LEVEL   "1"
#define HELLO_TIMEOUT 5 /* seconds */

struct _MMImsChannelMtkEccci {
    guint                              slot;
    gpointer                           log_object; /* not a reference */
    const MMImsChannelMtkEccciEvents  *events;
    gpointer                           user_data;

    gchar                             *path;
    uid_t                              peer;
    gint                               listen_fd;
    guint                              listen_id;
    gint                               fd;
    guint                              fd_id;
    guint                              hello_id;
    gboolean                           greeted;
    gboolean                           has_calls;
    gboolean                           closing;    /* the last words are read, nothing can be sent */
    gint64                             generation; /* 0: none */
};

/* Fields of a message, pointers into its text */
typedef struct {
    const gchar *type;
    gint64       generation;
    guint        n;
    const gchar *keys[MAX_FIELDS];
    const gchar *values[MAX_FIELDS];
} Message;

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
mm_ims_channel_mtk_eccci_available (void)
{
    uid_t uid;

    return find_peer (&uid);
}

gboolean
mm_ims_channel_mtk_eccci_is_connected (MMImsChannelMtkEccci *self)
{
    return self->fd >= 0 && self->greeted && !self->closing;
}

/*****************************************************************************/
/* Connection */

static void read_last_words (MMImsChannelMtkEccci *self);

static void
disconnect (MMImsChannelMtkEccci *self)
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
    if (self->has_calls) {
        self->closing = TRUE;
        shutdown (self->fd, SHUT_RDWR);
        read_last_words (self);
        self->closing = FALSE;
        self->has_calls = FALSE;
    }
    close (self->fd);
    self->fd = -1;
    self->greeted = FALSE;
    if (greeted)
        self->events->disconnected (self->user_data);
}

static void
fail (MMImsChannelMtkEccci *self,
      const gchar          *why)
{
    mm_obj_warn (self->log_object, "channel to the IMS service: %s, closed", why);
    disconnect (self);
}

static void
message_header (GString     *text,
                const gchar *type,
                guint        slot,
                gint64       generation)
{
    g_string_append_printf (text, MAGIC " %d %s %u %" G_GINT64_FORMAT "\n", CHANNEL_VERSION, type, slot, generation);
}

/* Clears the text */
static void
send_text (MMImsChannelMtkEccci *self,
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
message_new (MMImsChannelMtkEccci *self,
             const gchar          *type,
             gint64                generation)
{
    /* no reallocation: it would leave copies */
    GString *text = g_string_sized_new (MAX_MESSAGE);

    message_header (text, type, self->slot, generation);
    return text;
}

static void
send_refuse (MMImsChannelMtkEccci *self,
             gint                  fd,
             const gchar          *reason)
{
    GString *text = message_new (self, "refuse", 0);

    g_string_append_printf (text, "reason=%s\n", reason);
    send (fd, text->str, text->len, MSG_NOSIGNAL | MSG_DONTWAIT);
    g_string_free (text, TRUE);
}

/*****************************************************************************/
/* Messages of the service */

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

static const gchar *
field (const Message *m,
       const gchar   *key)
{
    guint i;

    for (i = 0; i < m->n; i++)
        if (g_str_equal (m->keys[i], key))
            return m->values[i];
    return NULL;
}

typedef enum {
    PARSED,
    PARSE_MALFORMED,
    PARSE_OTHER_VERSION
} ParseResult;

/* Cuts the text into pieces */
static ParseResult
parse (MMImsChannelMtkEccci *self,
       gchar                *text,
       gsize                 len,
       Message              *m)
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
    if (n < 2 || !g_str_equal (head[0], MAGIC) || !parse_number (head[1], &value))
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
        if (!eq || eq == p || m->n == MAX_FIELDS)
            return PARSE_MALFORMED;
        *eq = '\0';
        if (field (m, p))
            return PARSE_MALFORMED;
        m->keys[m->n] = p;
        m->values[m->n++] = eq + 1;
    }
    return PARSED;
}

static gboolean
parse_answer (const gchar *str,
              gboolean     pending,
              MMImsAnswer *answer)
{
    if (!str)
        return FALSE;
    if (g_str_equal (str, "yes"))
        *answer = MM_IMS_YES;
    else if (g_str_equal (str, "no"))
        *answer = MM_IMS_NO;
    else if (g_str_equal (str, "unknown"))
        *answer = MM_IMS_UNKNOWN;
    else if (pending && g_str_equal (str, "pending"))
        *answer = MM_IMS_PENDING;
    else
        return FALSE;
    return TRUE;
}

static gboolean
parse_status (const Message *m,
              MMImsStatus   *status)
{
    static const struct {
        const gchar *name;
        MMImsReason  reason;
    } reasons[] = {
        { "none",                  MM_IMS_REASON_NONE },
        { "unknown",               MM_IMS_REASON_UNKNOWN },
        { "timeout",               MM_IMS_REASON_TIMEOUT },
        { "error",                 MM_IMS_REASON_ERROR },
        { "no-network",            MM_IMS_REASON_NO_NETWORK },
        { "sim-rejected",          MM_IMS_REASON_SIM_REJECTED },
        { "registration-rejected", MM_IMS_REASON_REGISTRATION_REJECTED },
        { "registration-expired",  MM_IMS_REASON_REGISTRATION_EXPIRED },
    };
    const gchar *reason = field (m, "reason");
    guint        i;

    memset (status, 0, sizeof (*status));
    if (!parse_answer (field (m, "registration"), TRUE, &status->registration) ||
        !parse_answer (field (m, "voice"), FALSE, &status->voice) ||
        !reason || !parse_number (field (m, "until"), &status->registered_until))
        return FALSE;
    for (i = 0; i < G_N_ELEMENTS (reasons); i++) {
        if (g_str_equal (reasons[i].name, reason)) {
            status->reason = reasons[i].reason;
            return TRUE;
        }
    }
    return FALSE;
}

static gboolean
is_call_name (const gchar *str)
{
    gsize len = str ? strspn (str, "0123456789abcdefghijklmnopqrstuvwxyz") : 0;

    return len >= 1 && len <= MM_IMS_CHANNEL_MTK_ECCCI_NAME_LEN && !str[len];
}

static gboolean
is_number (const gchar *str)
{
    gsize len;

    if (*str == '+')
        str++;
    len = strspn (str, "0123456789");
    return len >= 1 && len <= 40 && !str[len];
}

static const gchar *
take_call (MMImsChannelMtkEccci *self,
           const Message        *m)
{
    static const gchar *states[] = { "leg", "dialing", "ringing", "incoming", "active", "held", "moved", "ended", NULL };
    const gchar              *leg = field (m, "leg");
    const gchar              *retry = field (m, "retry");
    MMImsChannelMtkEccciCall  call = {
        .call   = field (m, "call"),
        .state  = field (m, "state"),
        .number = field (m, "number"),
        .reason = field (m, "reason"),
    };

    if (!is_call_name (call.call) || !call.state || !g_strv_contains (states, call.state) ||
        (call.number && !is_number (call.number)))
        return "a wrong value in call";
    if (g_str_equal (call.state, "incoming")) {
        if (!leg || (!g_str_equal (leg, "yes") && !g_str_equal (leg, "no")))
            return "a wrong value in call";
        call.leg = g_str_equal (leg, "yes");
        if (!m->generation || m->generation != self->generation || self->closing)
            return NULL;
    } else if (g_str_equal (call.state, "ended")) {
        if (!call.reason || !retry || (!g_str_equal (retry, "cs") && !g_str_equal (retry, "no")))
            return "a wrong value in call";
        call.retry = g_str_equal (retry, "cs");
    }
    self->events->call (&call, self->user_data);
    return NULL;
}

/* NULL: fine, else what is wrong. Nothing here may be used after an event: it can close the channel. */
static const gchar *
take_message (MMImsChannelMtkEccci *self,
              const Message        *m)
{
    MMImsStatus  status;
    gint64       id = 0;
    gboolean     current = m->generation && m->generation == self->generation;

    if (!self->greeted) {
        GString *text;

        if (!g_str_equal (m->type, "hello") || m->generation)
            return "no hello";
        g_source_remove (self->hello_id);
        self->hello_id = 0;
        self->greeted = TRUE;
        self->has_calls = (g_strcmp0 (field (m, "calls"), CALLS_LEVEL) == 0);
        text = message_new (self, "hello", 0);
        g_string_append (text, "calls=" CALLS_LEVEL "\n");
        send_text (self, self->fd, text);
        if (self->fd >= 0) {
            mm_obj_info (self->log_object, "the IMS service is connected");
            self->events->connected (self->user_data);
        }
        return NULL;
    }

    /* the values are checked also when the generation is not the present one */
    if (g_str_equal (m->type, "aka")) {
        const gchar *app = field (m, "app");
        const gchar *rand = field (m, "rand");
        const gchar *autn = field (m, "autn");

        if (!parse_number (field (m, "id"), &id) || !id || !app || !rand || !autn ||
            (!g_str_equal (app, "usim") && !g_str_equal (app, "isim")) ||
            !mm_mtk_eccci_is_hex (rand, 32) || !mm_mtk_eccci_is_hex (autn, 32))
            return "a wrong value in aka";
        if (current)
            self->events->aka ((guint64) id, app, rand, autn, self->user_data);
    } else if (g_str_equal (m->type, "net")) {
        if (!parse_number (field (m, "id"), &id) || !id)
            return "a wrong value in net";
        if (current)
            self->events->net ((guint64) id, self->user_data);
    } else if (g_str_equal (m->type, "status")) {
        if (!parse_status (m, &status))
            return "a wrong value in status";
        if (current)
            self->events->status (&status, self->user_data);
    } else if (g_str_equal (m->type, "stopped")) {
        if (current)
            self->events->stopped (self->user_data);
    } else if (self->has_calls && g_str_equal (m->type, "calls")) {
        const gchar *ready = field (m, "ready");

        if (!ready || (!g_str_equal (ready, "yes") && !g_str_equal (ready, "no")))
            return "a wrong value in calls";
        if (current)
            self->events->calls (g_str_equal (ready, "yes"), self->user_data);
    } else if (self->has_calls && g_str_equal (m->type, "call")) {
        return take_call (self, m);
    } else if (self->has_calls && g_str_equal (m->type, "done")) {
        const gchar *ok = field (m, "ok");

        if (!parse_number (field (m, "id"), &id) || !id || !ok || (!g_str_equal (ok, "yes") && !g_str_equal (ok, "no")))
            return "a wrong value in done";
        if (current)
            self->events->done ((guint64) id, g_str_equal (ok, "yes"), self->user_data);
    } else
        return "a message of an unknown type";
    return NULL;
}

static void
read_last_words (MMImsChannelMtkEccci *self)
{
    gchar   text[MAX_MESSAGE + 1];
    gssize  len;
    Message m;

    while ((len = recv (self->fd, text, sizeof (text), MSG_DONTWAIT)) > 0) {
        if (len <= MAX_MESSAGE && parse (self, text, (gsize) len, &m) == PARSED && g_str_equal (m.type, "call"))
            take_call (self, &m);
        explicit_bzero (text, sizeof (text));
    }
}

static gboolean
data_cb (gint          fd,
         GIOCondition  condition,
         gpointer      user_data)
{
    MMImsChannelMtkEccci *self = user_data;
    gchar                 text[MAX_MESSAGE + 1];
    gssize                len;
    Message               m;
    ParseResult           result;
    const gchar          *wrong = NULL;

    len = recv (fd, text, sizeof (text), MSG_DONTWAIT);
    if (len < 0 && (errno == EAGAIN || errno == EINTR))
        return G_SOURCE_CONTINUE;
    if (len <= 0) {
        if (self->greeted)
            mm_obj_info (self->log_object, "the IMS service has gone");
        disconnect (self);
        return G_SOURCE_CONTINUE; /* the source has been removed */
    }

    result = (len > MAX_MESSAGE) ? PARSE_MALFORMED : parse (self, text, (gsize) len, &m);
    if (result == PARSED) {
        mm_obj_dbg (self->log_object, "IMS service: %s", m.type);
        wrong = take_message (self, &m);
    } else if (result == PARSE_MALFORMED)
        wrong = "a message that cannot be read";
    explicit_bzero (text, sizeof (text));
    if (wrong)
        fail (self, wrong);
    else if (result == PARSE_OTHER_VERSION) {
        mm_obj_warn (self->log_object, "the IMS service speaks another version of the channel than %d", CHANNEL_VERSION);
        send_refuse (self, self->fd, "version-mismatch");
        disconnect (self);
        self->events->version_differs (self->user_data);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean
hello_timeout_cb (MMImsChannelMtkEccci *self)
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
    MMImsChannelMtkEccci *self = user_data;
    struct ucred          who;
    socklen_t             len = sizeof (who);
    gint                  fd;

    fd = accept4 (listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
        return G_SOURCE_CONTINUE;
    if (getsockopt (fd, SOL_SOCKET, SO_PEERCRED, &who, &len) < 0 || who.uid != self->peer) {
        mm_obj_warn (self->log_object, "channel to the IMS service: another account wanted it");
        close (fd);
        return G_SOURCE_CONTINUE;
    }
    if (self->fd >= 0) {
        mm_obj_warn (self->log_object, "channel to the IMS service: in use, a second one refused");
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
mm_ims_channel_mtk_eccci_open (MMImsChannelMtkEccci  *self,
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
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "the IMS service is not installed");
        return FALSE;
    }
    path = g_strdup_printf ("%s/sim%u", directory, self->slot);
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
mm_ims_channel_mtk_eccci_close (MMImsChannelMtkEccci *self)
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

MMImsChannelMtkEccci *
mm_ims_channel_mtk_eccci_new (guint                              slot,
                              gpointer                           log_object,
                              const MMImsChannelMtkEccciEvents  *events,
                              gpointer                           user_data)
{
    MMImsChannelMtkEccci *self = g_new0 (MMImsChannelMtkEccci, 1);

    self->slot = slot;
    self->log_object = log_object;
    self->events = events;
    self->user_data = user_data;
    self->listen_fd = -1;
    self->fd = -1;
    return self;
}

void
mm_ims_channel_mtk_eccci_free (MMImsChannelMtkEccci *self)
{
    mm_ims_channel_mtk_eccci_close (self);
    g_free (self);
}

/*****************************************************************************/
/* Generation and messages to the service */

void
mm_ims_channel_mtk_eccci_begin_generation (MMImsChannelMtkEccci *self)
{
    /* of all slots, and also of a modem object that was here before */
    static gint64   last;
    struct timespec now;

    clock_gettime (CLOCK_BOOTTIME, &now);
    last = MAX (last + 1, (gint64) now.tv_sec * 1000 + now.tv_nsec / 1000000);
    self->generation = last;
}

void
mm_ims_channel_mtk_eccci_end_generation (MMImsChannelMtkEccci *self)
{
    self->generation = 0;
}

void
mm_ims_channel_mtk_eccci_send_session (MMImsChannelMtkEccci              *self,
                                       const MMImsChannelMtkEccciSession *session,
                                       gboolean                           service)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->generation)
        return;
    text = message_new (self, "session", self->generation);
    /* the identities of the ISIM are not read, so the USIM has to answer the challenges */
    g_string_append_printf (text, "imsi=%s\nmcc=%s\nmnc=%s\napp=usim\ndev=%s\naddress=%s\npcscf=%s\nservice=%s\n",
                            session->imsi, session->mcc, session->mnc, session->dev, session->address, session->pcscf,
                            service ? "yes" : "no");
    if (session->imei)
        g_string_append_printf (text, "imei=%s\n", session->imei);
    if (session->emergency)
        g_string_append_printf (text, "emergency=%s\n", session->emergency);
    if (session->ebi)
        g_string_append_printf (text, "ebi=%u\n", session->ebi);
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_send_net (MMImsChannelMtkEccci *self,
                                   guint64               id,
                                   gboolean              service,
                                   guint                 ebi,
                                   guint                 voice_ebi)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->generation)
        return;
    text = message_new (self, "net", self->generation);
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\nservice=%s\n", id, service ? "yes" : "no");
    if (ebi)
        g_string_append_printf (text, "ebi=%u\n", ebi);
    if (voice_ebi)
        g_string_append_printf (text, "voice-ebi=%u\n", voice_ebi);
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_send_aka (MMImsChannelMtkEccci *self,
                                   guint64               id,
                                   const MMMtkEccciAka  *aka)
{
    static const gchar *results[] = {
        [MM_MTK_ECCCI_AKA_ERROR]   = "error",
        [MM_MTK_ECCCI_AKA_OK]      = "ok",
        [MM_MTK_ECCCI_AKA_SYNC]    = "sync",
        [MM_MTK_ECCCI_AKA_MAC]     = "mac",
        [MM_MTK_ECCCI_AKA_REFUSED] = "refused",
        [MM_MTK_ECCCI_AKA_NO_APP]  = "no-app",
        [MM_MTK_ECCCI_AKA_LOCKED]  = "locked",
        [MM_MTK_ECCCI_AKA_BUSY]    = "busy",
        [MM_MTK_ECCCI_AKA_TIMEOUT] = "timeout",
    };
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->generation)
        return;
    mm_obj_dbg (self->log_object, "answer of the SIM card to the challenge of the network: %s", results[aka->result]);
    text = message_new (self, "aka-result", self->generation);
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\nresult=%s\n", id, results[aka->result]);
    /* appended, not printed: printf has a buffer of its own */
    if (aka->result == MM_MTK_ECCCI_AKA_OK) {
        g_string_append (text, "res=");
        g_string_append (text, aka->res);
        g_string_append (text, "\nck=");
        g_string_append (text, aka->ck);
        g_string_append (text, "\nik=");
        g_string_append (text, aka->ik);
        g_string_append (text, "\n");
    } else if (aka->result == MM_MTK_ECCCI_AKA_SYNC) {
        g_string_append (text, "auts=");
        g_string_append (text, aka->auts);
        g_string_append (text, "\n");
    }
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_send_stop (MMImsChannelMtkEccci *self,
                                    const gchar          *reason,
                                    gboolean              network,
                                    guint                 limit)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->generation)
        return;
    text = message_new (self, "stop", self->generation);
    g_string_append_printf (text, "reason=%s\nnetwork=%s\nlimit=%u\n", reason, network ? "yes" : "no", limit);
    send_text (self, self->fd, text);
}

static void
send_call (MMImsChannelMtkEccci *self,
           const gchar          *type,
           const gchar          *name,
           const gchar          *key,
           const gchar          *value)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->has_calls || !self->generation)
        return;
    text = message_new (self, type, self->generation);
    g_string_append_printf (text, "call=%s\n", name);
    if (value)
        g_string_append_printf (text, "%s=%s\n", key, value);
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_dial (MMImsChannelMtkEccci *self,
                               const gchar          *name,
                               const gchar          *number)
{
    send_call (self, "dial", name, "number", number);
}

void
mm_ims_channel_mtk_eccci_accept (MMImsChannelMtkEccci *self,
                                 const gchar          *name)
{
    send_call (self, "accept", name, NULL, NULL);
}

void
mm_ims_channel_mtk_eccci_hangup (MMImsChannelMtkEccci *self,
                                 const gchar          *name,
                                 const gchar          *reason)
{
    send_call (self, "hangup", name, "reason", reason);
}

void
mm_ims_channel_mtk_eccci_switch (MMImsChannelMtkEccci *self,
                                 guint64               id,
                                 const gchar          *from,
                                 const gchar          *to,
                                 gboolean              end)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->has_calls || !self->generation)
        return;
    text = message_new (self, "switch", self->generation);
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\n", id);
    if (from)
        g_string_append_printf (text, "from=%s\n", from);
    if (to)
        g_string_append_printf (text, "to=%s\n", to);
    g_string_append_printf (text, "end=%s\n", end ? "yes" : "no");
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_dtmf (MMImsChannelMtkEccci *self,
                               guint64               id,
                               const gchar          *name,
                               const gchar          *digits)
{
    GString *text;

    if (!mm_ims_channel_mtk_eccci_is_connected (self) || !self->has_calls || !self->generation)
        return;
    text = message_new (self, "dtmf", self->generation);
    g_string_append_printf (text, "id=%" G_GUINT64_FORMAT "\ncall=%s\ndigits=%s\n", id, name, digits);
    send_text (self, self->fd, text);
}

void
mm_ims_channel_mtk_eccci_drop (MMImsChannelMtkEccci *self)
{
    disconnect (self);
}
