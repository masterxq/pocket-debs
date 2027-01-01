// SPDX-License-Identifier: GPL-2.0-or-later

#include <errno.h>
#include <glib-unix.h>
#include <linux/qrtr.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "qmi.h"

#define QMI_REQUEST 0
#define QMI_RESPONSE 2
#define QMI_INDICATION 4
#define QMI_TLV_RESULT 2
#define QMI_TIMEOUT_SECS 10

struct header {
	guint8 type;
	guint16 transaction;
	guint16 id;
	guint16 length;
} __attribute__((packed));

struct request {
	QmiClient *client;
	guint16 transaction;
	QmiAnswer answer;
	gpointer data;
	guint timeout;
};

struct qmi_client {
	int fd;
	guint source;
	struct sockaddr_qrtr service;
	guint16 transaction;
	GHashTable *requests;	/* by transaction */
	QmiIndication indication;
	gpointer data;
	gboolean *freed;	/* set while a callback runs */
};

/* A value of the given length at least, in the order of the modem, which is little endian like all phones */
static gboolean get_value(const QmiPacket *packet, guint8 type, void *value, gsize length)
{
	QmiTlv tlv;

	if (!qmi_packet_get(packet, type, &tlv) || tlv.length < length)
		return FALSE;
	memcpy(value, tlv.value, length);
	return TRUE;
}

gboolean qmi_packet_get(const QmiPacket *packet, guint8 type, QmiTlv *tlv)
{
	const guint8 *p = packet->data, *end = packet->data + packet->length;

	while (end - p >= 3) {
		tlv->type = p[0];
		tlv->length = p[1] | p[2] << 8;
		tlv->value = p + 3;
		if (tlv->length > end - tlv->value)
			return FALSE;
		if (tlv->type == type)
			return TRUE;
		p = tlv->value + tlv->length;
	}

	return FALSE;
}

gboolean qmi_packet_get_u8(const QmiPacket *packet, guint8 type, guint8 *value)
{
	return get_value(packet, type, value, sizeof(*value));
}

gboolean qmi_packet_get_u16(const QmiPacket *packet, guint8 type, guint16 *value)
{
	if (!get_value(packet, type, value, sizeof(*value)))
		return FALSE;
	*value = GUINT16_FROM_LE(*value);
	return TRUE;
}

gboolean qmi_packet_get_u32(const QmiPacket *packet, guint8 type, guint32 *value)
{
	if (!get_value(packet, type, value, sizeof(*value)))
		return FALSE;
	*value = GUINT32_FROM_LE(*value);
	return TRUE;
}

gboolean qmi_packet_get_u64(const QmiPacket *packet, guint8 type, guint64 *value)
{
	if (!get_value(packet, type, value, sizeof(*value)))
		return FALSE;
	*value = GUINT64_FROM_LE(*value);
	return TRUE;
}

void qmi_add(GByteArray *body, guint8 type, const void *value, guint16 length)
{
	guint8 head[] = { type, length & 0xff, length >> 8 };

	g_byte_array_append(body, head, sizeof(head));
	g_byte_array_append(body, value, length);
}

void qmi_add_u8(GByteArray *body, guint8 type, guint8 value)
{
	qmi_add(body, type, &value, sizeof(value));
}

void qmi_add_u16(GByteArray *body, guint8 type, guint16 value)
{
	value = GUINT16_TO_LE(value);
	qmi_add(body, type, &value, sizeof(value));
}

void qmi_add_u32(GByteArray *body, guint8 type, guint32 value)
{
	value = GUINT32_TO_LE(value);
	qmi_add(body, type, &value, sizeof(value));
}

void qmi_add_u64(GByteArray *body, guint8 type, guint64 value)
{
	value = GUINT64_TO_LE(value);
	qmi_add(body, type, &value, sizeof(value));
}

static void request_free(gpointer data)
{
	struct request *request = data;

	g_source_remove(request->timeout);
	g_free(request);
}

static void answer_request(struct request *request, int result, const QmiPacket *packet)
{
	QmiClient *client = request->client;
	QmiAnswer answer = request->answer;
	gpointer data = request->data;

	g_hash_table_remove(client->requests, GUINT_TO_POINTER(request->transaction));
	if (answer != NULL)
		answer(client, result, packet, data);
}

static gboolean on_timeout(gpointer data)
{
	struct request *request = data;

	/* The source goes with the request */
	answer_request(request, QMI_RESULT_NO_ANSWER, NULL);
	return G_SOURCE_CONTINUE;
}

static void handle_response(QmiClient *client, guint16 transaction, const QmiPacket *packet)
{
	struct request *request;
	int result = QMI_RESULT_NO_ANSWER;
	QmiTlv tlv;

	request = g_hash_table_lookup(client->requests, GUINT_TO_POINTER((guint)transaction));
	if (request == NULL)
		return;
	if (qmi_packet_get(packet, QMI_TLV_RESULT, &tlv) && tlv.length >= 4) {
		if (tlv.value[0] || tlv.value[1])
			result = MAX(tlv.value[2] | tlv.value[3] << 8, 1);
		else
			result = QMI_RESULT_OK;
	}
	answer_request(request, result, packet);
}

static gboolean on_readable(gint fd, GIOCondition condition, gpointer data)
{
	static guint8 buffer[65536];
	QmiClient *client = data;
	struct sockaddr_qrtr from;
	socklen_t from_length = sizeof(from);
	struct header header;
	gboolean freed = FALSE;
	QmiPacket packet;
	gssize n;

	n = recvfrom(fd, buffer, sizeof(buffer), MSG_DONTWAIT, (struct sockaddr *)&from, &from_length);
	if (n < (gssize)sizeof(header) || from.sq_node != client->service.sq_node ||
	    from.sq_port != client->service.sq_port)
		return G_SOURCE_CONTINUE;

	memcpy(&header, buffer, sizeof(header));
	packet.id = GUINT16_FROM_LE(header.id);
	packet.data = buffer + sizeof(header);
	packet.length = MIN(GUINT16_FROM_LE(header.length), n - sizeof(header));

	client->freed = &freed;
	if (header.type == QMI_RESPONSE)
		handle_response(client, GUINT16_FROM_LE(header.transaction), &packet);
	else if (header.type == QMI_INDICATION && client->indication != NULL)
		client->indication(client, &packet, client->data);
	explicit_bzero(buffer, n);
	if (freed)
		return G_SOURCE_REMOVE;
	client->freed = NULL;
	return G_SOURCE_CONTINUE;
}

QmiClient *qmi_client_new(guint32 node, guint32 port, QmiIndication indication, gpointer data)
{
	QmiClient *client;
	int fd;

	fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) {
		g_warning("no QRTR socket: %s", g_strerror(errno));
		return NULL;
	}

	client = g_new0(QmiClient, 1);
	client->fd = fd;
	client->service.sq_family = AF_QIPCRTR;
	client->service.sq_node = node;
	client->service.sq_port = port;
	client->indication = indication;
	client->data = data;
	client->requests = g_hash_table_new_full(NULL, NULL, NULL, request_free);
	client->source = g_unix_fd_add(fd, G_IO_IN, on_readable, client);
	return client;
}

void qmi_client_free(QmiClient *client)
{
	if (client == NULL)
		return;
	/* The source that calls us goes with its return value */
	if (client->freed != NULL)
		*client->freed = TRUE;
	else
		g_source_remove(client->source);
	g_hash_table_destroy(client->requests);
	close(client->fd);
	g_free(client);
}

void qmi_client_request(QmiClient *client, guint16 id, GByteArray *body, QmiAnswer answer, gpointer data)
{
	g_autoptr(GByteArray) contents = body != NULL ? body : g_byte_array_new();
	struct request *request;
	struct header header;

	do {
		client->transaction++;
	} while (client->transaction == 0 ||
		 g_hash_table_contains(client->requests, GUINT_TO_POINTER((guint)client->transaction)));

	header.type = QMI_REQUEST;
	header.transaction = GUINT16_TO_LE(client->transaction);
	header.id = GUINT16_TO_LE(id);
	header.length = GUINT16_TO_LE(contents->len);
	g_byte_array_prepend(contents, (const guint8 *)&header, sizeof(header));

	request = g_new0(struct request, 1);
	request->client = client;
	request->transaction = client->transaction;
	request->answer = answer;
	request->data = data;
	request->timeout = g_timeout_add_seconds(QMI_TIMEOUT_SECS, on_timeout, request);
	g_hash_table_insert(client->requests, GUINT_TO_POINTER((guint)request->transaction), request);

	/* If it cannot be sent, the timeout tells */
	if (sendto(client->fd, contents->data, contents->len, 0,
		   (struct sockaddr *)&client->service, sizeof(client->service)) < 0)
		g_info("message 0x%04x not sent: %s", id, g_strerror(errno));
}

/* Services */

struct qmi_services {
	int fd;
	guint source;
	guint32 node;
	GHashTable *ports;	/* by service */
	QmiServicesChanged changed;
	gpointer data;
};

static gboolean on_service(gint fd, GIOCondition condition, gpointer data)
{
	QmiServices *services = data;
	struct qrtr_ctrl_pkt packet;
	guint32 service, port;
	gpointer key;

	if (recv(fd, &packet, sizeof(packet), MSG_DONTWAIT) < (gssize)sizeof(packet))
		return G_SOURCE_CONTINUE;
	service = GUINT32_FROM_LE(packet.server.service);
	port = GUINT32_FROM_LE(packet.server.port);
	if (service == 0 || GUINT32_FROM_LE(packet.server.node) != services->node)
		return G_SOURCE_CONTINUE;
	key = GUINT_TO_POINTER(service);

	if (GUINT32_FROM_LE(packet.cmd) == QRTR_TYPE_NEW_SERVER) {
		if (GPOINTER_TO_UINT(g_hash_table_lookup(services->ports, key)) == port)
			return G_SOURCE_CONTINUE;
		g_hash_table_insert(services->ports, key, GUINT_TO_POINTER(port));
	} else if (GUINT32_FROM_LE(packet.cmd) == QRTR_TYPE_DEL_SERVER) {
		if (GPOINTER_TO_UINT(g_hash_table_lookup(services->ports, key)) != port)
			return G_SOURCE_CONTINUE;
		g_hash_table_remove(services->ports, key);
	} else {
		return G_SOURCE_CONTINUE;
	}
	services->changed(services->data);
	return G_SOURCE_CONTINUE;
}

QmiServices *qmi_services_new(guint32 node, QmiServicesChanged changed, gpointer data)
{
	static const guint32 wanted[] = { QMI_SERVICE_WDS, QMI_SERVICE_WDA, QMI_SERVICE_DSD };
	struct sockaddr_qrtr self;
	socklen_t length = sizeof(self);
	QmiServices *services;
	guint i;
	int fd;

	fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0 || getsockname(fd, (struct sockaddr *)&self, &length) < 0) {
		g_warning("no QRTR socket: %s", g_strerror(errno));
		if (fd >= 0)
			close(fd);
		return NULL;
	}

	services = g_new0(QmiServices, 1);
	services->fd = fd;
	services->node = node;
	services->changed = changed;
	services->data = data;
	services->ports = g_hash_table_new(NULL, NULL);
	services->source = g_unix_fd_add(fd, G_IO_IN, on_service, services);

	self.sq_port = QRTR_PORT_CTRL;
	for (i = 0; i < G_N_ELEMENTS(wanted); i++) {
		struct qrtr_ctrl_pkt packet = {
			.cmd = GUINT32_TO_LE(QRTR_TYPE_NEW_LOOKUP),
			.server.service = GUINT32_TO_LE(wanted[i]),
		};

		if (sendto(fd, &packet, sizeof(packet), 0, (struct sockaddr *)&self, sizeof(self)) < 0)
			g_warning("cannot look for the services of the modem: %s", g_strerror(errno));
	}
	return services;
}

void qmi_services_free(QmiServices *services)
{
	if (services == NULL)
		return;
	g_source_remove(services->source);
	g_hash_table_destroy(services->ports);
	close(services->fd);
	g_free(services);
}

guint32 qmi_services_get(QmiServices *services, guint32 service)
{
	return GPOINTER_TO_UINT(g_hash_table_lookup(services->ports, GUINT_TO_POINTER(service)));
}
