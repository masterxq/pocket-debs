/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Voice over IMS: a private channel to a service of the phone, one socket for
 * each SIM slot. For plugins whose modem leaves a part of IMS to the phone;
 * the common part itself (mm-iface-modem-ims.c) needs none.
 */

#ifndef MM_IMS_CHANNEL_H
#define MM_IMS_CHANNEL_H

#include <glib.h>

#define MM_IMS_CHANNEL_MAX_FIELDS 32

typedef struct _MMImsChannel MMImsChannel;

/* A message of the service, pointers into its text: valid only while it is passed on */
typedef struct {
    const gchar *type;
    gint64       generation;
    guint        n;
    const gchar *keys[MM_IMS_CHANNEL_MAX_FIELDS];
    const gchar *values[MM_IMS_CHANNEL_MAX_FIELDS];
} MMImsMessage;

/* What is behind the socket. The channel may be closed in each of the functions, but not freed. */
typedef struct {
    const gchar *magic;   /* first word of every message */
    const gchar *socket;  /* its name, the slot follows */
    const gchar *service; /* for the log */
    const gchar *hello;   /* fields of our hello, NULL: none */

    void          (* connected)       (const MMImsMessage *hello, /* the versions fit */
                                       gpointer            user_data);
    void          (* disconnected)    (gpointer            user_data); /* after connected() */
    void          (* version_differs) (gpointer            user_data);
    /* current: of the running generation. NULL: fine, else what is wrong with it; that closes the connection. */
    const gchar * (* message)         (const MMImsMessage *message,
                                       gboolean            current,
                                       gpointer            user_data);
    /* What was read of a connection that is being closed from here, after mm_ims_channel_keep_last_words() */
    void          (* last_word)       (const MMImsMessage *message,
                                       gpointer            user_data);
} MMImsChannelKind;

/* Whether the service is installed: its account and the directory for the sockets */
gboolean      mm_ims_channel_available (void);

/* kind: a constant. log_object is not referenced. */
MMImsChannel *mm_ims_channel_new   (const MMImsChannelKind  *kind,
                                    guint                    slot,
                                    gpointer                 log_object,
                                    gpointer                 user_data);
void          mm_ims_channel_free  (MMImsChannel            *self);

/* The socket is there from open() to close() */
gboolean      mm_ims_channel_open  (MMImsChannel            *self,
                                    GError                 **error);
void          mm_ims_channel_close (MMImsChannel            *self);
/* Closes the connection only */
void          mm_ims_channel_drop  (MMImsChannel            *self);
gboolean      mm_ims_channel_is_connected (MMImsChannel     *self);
void          mm_ims_channel_keep_last_words (MMImsChannel  *self);

/* A new generation; ends the one before. It goes on until end_generation(), also without a connection. */
void          mm_ims_channel_begin_generation (MMImsChannel *self);
void          mm_ims_channel_end_generation   (MMImsChannel *self);

/* A message of the running generation, NULL: there is none or no connection. Lines are appended to it, "key=value\n".
 * It is not copied by appending, and cleared when it is sent. When it cannot be sent the channel closes, before
 * send() returns. */
GString      *mm_ims_channel_message  (MMImsChannel         *self,
                                       const gchar          *type);
void          mm_ims_channel_send     (MMImsChannel         *self,
                                       GString              *text);

/* The answer of the SIM card, to the message "aka" with this id. result: ok (res, ck, ik), sync (auts), mac, refused,
 * no-app, locked, busy, timeout, error. */
void          mm_ims_channel_send_aka (MMImsChannel         *self,
                                       guint64               id,
                                       const gchar          *result,
                                       const gchar          *res,
                                       const gchar          *ck,
                                       const gchar          *ik,
                                       const gchar          *auts);

/* NULL: not in the message */
const gchar  *mm_ims_message_get       (const MMImsMessage  *message,
                                        const gchar         *key);
/* Decimal digits only */
gboolean      mm_ims_message_get_number (const MMImsMessage *message,
                                         const gchar        *key,
                                         gint64             *value);
/* A complete and correct "aka" */
gboolean      mm_ims_message_get_aka    (const MMImsMessage *message,
                                         guint64            *id,
                                         const gchar       **app,
                                         const gchar       **rand,
                                         const gchar       **autn);

#endif /* MM_IMS_CHANNEL_H */
