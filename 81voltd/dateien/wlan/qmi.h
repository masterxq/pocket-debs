/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A QMI client on a QRTR socket of its own. The messages used here are not in
 * libqmi, and some of them carry keys: nothing of their contents is logged.
 */
#ifndef WLAN_QMI_H
#define WLAN_QMI_H

#include <glib.h>

#define QMI_SERVICE_WDS 1
#define QMI_SERVICE_WDA 26
#define QMI_SERVICE_DSD 42

typedef struct qmi_client QmiClient;

/* Results besides the error codes of the protocol */
#define QMI_RESULT_OK 0
#define QMI_RESULT_NO_ANSWER -1

typedef struct {
	guint8 type;
	guint16 length;
	const guint8 *value;
} QmiTlv;

/* A received message; the data is only valid during the callback and wiped after it. */
typedef struct {
	guint16 id;
	const guint8 *data;
	gsize length;
} QmiPacket;

gboolean qmi_packet_get(const QmiPacket *packet, guint8 type, QmiTlv *tlv);
/* FALSE if the value is missing or shorter */
gboolean qmi_packet_get_u8(const QmiPacket *packet, guint8 type, guint8 *value);
gboolean qmi_packet_get_u16(const QmiPacket *packet, guint8 type, guint16 *value);
gboolean qmi_packet_get_u32(const QmiPacket *packet, guint8 type, guint32 *value);
gboolean qmi_packet_get_u64(const QmiPacket *packet, guint8 type, guint64 *value);

/* The contents of a request */
void qmi_add(GByteArray *body, guint8 type, const void *value, guint16 length);
void qmi_add_u8(GByteArray *body, guint8 type, guint8 value);
void qmi_add_u16(GByteArray *body, guint8 type, guint16 value);
void qmi_add_u32(GByteArray *body, guint8 type, guint32 value);
void qmi_add_u64(GByteArray *body, guint8 type, guint64 value);

typedef void (*QmiAnswer)(QmiClient *client, int result, const QmiPacket *answer, gpointer data);
typedef void (*QmiIndication)(QmiClient *client, const QmiPacket *indication, gpointer data);

/* NULL if there is no socket. The client is known to the service with its first request. */
QmiClient *qmi_client_new(guint32 node, guint32 port, QmiIndication indication, gpointer data);
/* Ends what the service holds for the client. Requests under way get no answer any more. */
void qmi_client_free(QmiClient *client);

/* Takes the body, NULL for none. The answer never comes from within this call; without one for some seconds the result is
 * QMI_RESULT_NO_ANSWER. */
void qmi_client_request(QmiClient *client, guint16 id, GByteArray *body, QmiAnswer answer, gpointer data);

/* The services of the modem */
typedef void (*QmiServicesChanged)(gpointer data);

typedef struct qmi_services QmiServices;

QmiServices *qmi_services_new(guint32 node, QmiServicesChanged changed, gpointer data);
void qmi_services_free(QmiServices *services);
/* Port of a service, 0 without one */
guint32 qmi_services_get(QmiServices *services, guint32 service);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(QmiClient, qmi_client_free)

#endif
