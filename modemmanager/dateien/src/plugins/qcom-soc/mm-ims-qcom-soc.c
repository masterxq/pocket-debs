/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The modem firmware registers at IMS by itself, if its configuration (PDC service) has settings for the network. Each
 * subscription has a configuration of its own. The modem forgets the choice when it restarts.
 */

#include <config.h>
#include <string.h>

#include "ModemManager.h"
#define _LIBMM_INSIDE_MM
#include <libmm-glib.h>
#include <libqmi-glib.h>

#include "mm-base-call.h"
#include "mm-base-sim.h"
#include "mm-call-list.h"
#include "mm-context.h"
#include "mm-errors-types.h"
#include "mm-iface-modem.h"
#include "mm-iface-modem-3gpp.h"
#include "mm-iface-modem-3gpp-profile-manager.h"
#include "mm-iface-modem-voice.h"
#include "mm-log-object.h"
#include "mm-port-qmi.h"
#include "mm-shared-qmi.h"
#include "mm-ims-qcom-soc.h"

#define IMS_APN       "ims"
#define GROUP_DEFAULT "default"
#define KEY_CONFIG    "config"
#define KEY_IP_TYPE   "ims-ip-type"
#define KEY_WIFI      "wifi-calling"

/* IMS settings of a subscription, which the modem keeps; libqmi has no TLV for the preference in the answer */
#define IMS_SET_SERVICES                0x008F
#define IMS_SET_SERVICES_TLV_VOICE      0x10
#define IMS_SET_SERVICES_TLV_WIFI       0x14
#define IMS_SET_SERVICES_TLV_PREFERENCE 0x15
#define IMS_GET_SERVICES                0x0090
#define IMS_GET_SERVICES_TLV_VOICE      0x11
#define IMS_GET_SERVICES_TLV_WIFI       0x15
#define IMS_GET_SERVICES_TLV_PREFERENCE 0x16
#define IMS_TIMEOUT_SECS                10

/* PDC messages; libqmi has no TLV for the subscription, which counts from 0 here */
#define PDC_TYPE_SOFTWARE               1
#define PDC_TLV_TYPE                    0x01
#define PDC_TLV_TOKEN                   0x10
#define PDC_IND_TLV_RESULT              0x01
#define PDC_GET_SELECTED                0x0022
#define PDC_GET_SELECTED_TLV_SUBS       0x11
#define PDC_GET_SELECTED_IND_TLV_ACTIVE 0x11
#define PDC_SET_SELECTED                0x0023
#define PDC_SET_SELECTED_TLV_SUBS       0x11
#define PDC_LIST                        0x0024
#define PDC_LIST_TLV_TYPE               0x11
#define PDC_LIST_IND_TLV_CONFIGS        0x11
#define PDC_ACTIVATE                    0x0027
#define PDC_ACTIVATE_TLV_SUBS           0x12
#define PDC_GET_INFO                    0x0028
#define PDC_GET_INFO_IND_TLV_NAME       0x12

#define PDC_TIMEOUT_SECS 10

/*****************************************************************************/

typedef enum {
    REINIT_NONE,
    REINIT_WAITS, /* for the end of the calls */
    REINIT_RUNS,
} Reinit;

typedef struct {
    QmiDevice *device;
    QmiClient *pdc;
    QmiClient *imsa;
    QmiClient *ims;        /* settings; only if the phone model offers Wi-Fi calling */
    guint      registration_id;
    guint      services_id;
    guint32    token;

    /* last reports of the modem */
    gboolean                     registration_known;
    QmiImsaImsRegistrationStatus registration;
    guint16                      registration_error;
    gboolean                     access_known;
    QmiImsaRegistrationTechnology access;
    gboolean                     voice_known;
    QmiImsaServiceStatus         voice;

    /* the active modem configuration is the one for the network of the SIM card */
    gboolean network_config;

    /* the wish waits for the end of the calls */
    gboolean waiting;
    /* a new modem configuration is active, but the modem object not yet made anew */
    Reinit   reinit;
} Private;

static GQuark private_quark;

static void
release_client (QmiDevice  *device,
                QmiClient **client)
{
    if (!*client)
        return;
    qmi_device_release_client (device, *client, QMI_DEVICE_RELEASE_CLIENT_FLAGS_RELEASE_CID, 3, NULL, NULL, NULL);
    g_clear_object (client);
}

static void
disconnect_reports (Private *priv)
{
    if (priv->registration_id)
        g_signal_handler_disconnect (priv->imsa, priv->registration_id);
    if (priv->services_id)
        g_signal_handler_disconnect (priv->imsa, priv->services_id);
    priv->registration_id = priv->services_id = 0;
}

static void
private_free (Private *priv)
{
    disconnect_reports (priv);
    if (priv->device) {
        release_client (priv->device, &priv->pdc);
        release_client (priv->device, &priv->imsa);
        release_client (priv->device, &priv->ims);
        g_object_unref (priv->device);
    }
    g_slice_free (Private, priv);
}

static Private *
get_private (gpointer self)
{
    Private *priv;

    if (G_UNLIKELY (!private_quark))
        private_quark = g_quark_from_static_string ("ims-qcom-soc-private-tag");

    priv = g_object_get_qdata (G_OBJECT (self), private_quark);
    if (!priv) {
        priv = g_slice_new0 (Private);
        g_object_set_qdata_full (G_OBJECT (self), private_quark, priv, (GDestroyNotify) private_free);
    }
    return priv;
}

/* From 0; the only one without a modem object per SIM */
static guint32
get_subscription_index (gpointer self)
{
    guint subscription;

    subscription = mm_shared_qmi_get_subscription (MM_SHARED_QMI (self));
    return subscription ? subscription - 1 : 0;
}

/*****************************************************************************/
/* Networks */

gchar *
mm_ims_qcom_soc_dup_networks_file (void)
{
    g_autofree gchar *path = NULL;
    const gchar      *root;

    root = mm_context_get_test_ims_root ();
    path = g_build_filename (root ? root : "/", MM_IMS_QCOM_SOC_NETWORKS_FILE, NULL);
    return g_file_test (path, G_FILE_TEST_IS_REGULAR) ? g_steal_pointer (&path) : NULL;
}

static GKeyFile *
load_networks (GError **error)
{
    g_autoptr(GKeyFile)  networks = NULL;
    g_autofree gchar    *path = NULL;

    path = mm_ims_qcom_soc_dup_networks_file ();
    if (!path) {
        g_set_error_literal (error, MM_CORE_ERROR, MM_CORE_ERROR_UNSUPPORTED,
                             "no modem configurations for voice over LTE known for this phone");
        return NULL;
    }
    networks = g_key_file_new ();
    if (!g_key_file_load_from_file (networks, path, G_KEY_FILE_NONE, error))
        return NULL;
    return g_steal_pointer (&networks);
}

/* Group of the network of a SIM card, NULL if there is none */
static gchar *
find_network (GKeyFile    *networks,
              const gchar *imsi)
{
    guint digits;

    for (digits = 6; imsi && strlen (imsi) > 6 && digits >= 5; digits--) {
        g_autofree gchar *group = NULL;

        group = g_strndup (imsi, digits);
        if (g_key_file_has_group (networks, group))
            return g_steal_pointer (&group);
    }
    return NULL;
}

/* Whether the network of a group has Wi-Fi calling, and what is preferred while there is LTE as well */
static gboolean
network_has_wifi_calling (GKeyFile                  *networks,
                          const gchar               *network,
                          QmiImsCallModePreference  *preference)
{
    g_autofree gchar *value = NULL;

    value = network ? g_key_file_get_string (networks, network, KEY_WIFI, NULL) : NULL;
    if (!g_strcmp0 (value, "wlan"))
        *preference = QMI_IMS_CALL_MODE_PREFERENCE_WIFI;
    else if (!g_strcmp0 (value, "cellular"))
        *preference = QMI_IMS_CALL_MODE_PREFERENCE_CELLULAR;
    else
        return FALSE;
    return TRUE;
}

/* Whether a configuration is one with voice over LTE of this file */
static gboolean
is_network_config (GKeyFile    *networks,
                   const gchar *config)
{
    g_auto(GStrv) groups = NULL;
    guint         i;

    groups = g_key_file_get_groups (networks, NULL);
    for (i = 0; groups[i]; i++) {
        g_autofree gchar *name = NULL;

        name = g_key_file_get_string (networks, groups[i], KEY_CONFIG, NULL);
        if (g_strcmp0 (groups[i], GROUP_DEFAULT) && !g_strcmp0 (name, config))
            return TRUE;
    }
    return FALSE;
}

static gboolean
has_config (GKeyFile    *networks,
            const gchar *network,
            const gchar *config)
{
    g_autofree gchar *name = NULL;

    name = network ? g_key_file_get_string (networks, network, KEY_CONFIG, NULL) : NULL;
    return name && !g_strcmp0 (name, config);
}

static gchar *
dup_imsi (gpointer self)
{
    g_autoptr(MMBaseSim) sim = NULL;

    g_object_get (self, MM_IFACE_MODEM_SIM, &sim, NULL);
    return sim ? mm_gdbus_sim_dup_imsi (MM_GDBUS_SIM (sim)) : NULL;
}

static gboolean
model_offers_wifi_calling (gpointer self)
{
    gboolean offered[MM_IMS_ACCESS_N] = { FALSE };

    mm_ims_settings_load_model (mm_context_get_test_ims_root (), offered, self);
    return offered[MM_IMS_ACCESS_WLAN];
}

/*****************************************************************************/
/* QMI clients of their own: not all are among the ones of the modem object */

static gboolean
ensure_clients_finish (gpointer       self,
                       GAsyncResult  *res,
                       GError       **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

/* Without this client there is no Wi-Fi calling, and voice over LTE is switched with the modem configuration only */
static void
ims_client_failed (GTask  *task,
                   GError *error)
{
    gpointer  self;
    Private  *priv;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    release_client (priv->device, &priv->ims);
    mm_obj_warn (self, "no access to the IMS settings: %s", error->message);
    g_error_free (error);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_bind_ready (QmiClientIms *client,
                GAsyncResult *res,
                GTask        *task)
{
    g_autoptr(QmiMessageImsBindOutput)  output = NULL;
    GError                             *error = NULL;

    output = qmi_client_ims_bind_finish (client, res, &error);
    if (!output || !qmi_message_ims_bind_output_get_result (output, &error)) {
        ims_client_failed (task, error);
        return;
    }
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
ims_allocate_ready (QmiDevice    *device,
                    GAsyncResult *res,
                    GTask        *task)
{
    g_autoptr(QmiMessageImsBindInput)  input = NULL;
    gpointer                           self;
    Private                           *priv;
    GError                            *error = NULL;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    priv->ims = qmi_device_allocate_client_finish (device, res, &error);
    if (!priv->ims) {
        ims_client_failed (task, error);
        return;
    }
    input = qmi_message_ims_bind_input_new ();
    qmi_message_ims_bind_input_set_binding (input, get_subscription_index (self), NULL);
    qmi_client_ims_bind (QMI_CLIENT_IMS (priv->ims), input, 5, NULL, (GAsyncReadyCallback) ims_bind_ready, task);
}

static void
ensure_ims (GTask *task)
{
    gpointer  self;
    Private  *priv;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    if (priv->ims) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    qmi_device_allocate_client (priv->device, QMI_SERVICE_IMS, QMI_CID_NONE, 10, NULL,
                                (GAsyncReadyCallback) ims_allocate_ready, task);
}

/* Without this client the registration is not known, but the switches work */
static void
imsa_client_failed (GTask  *task,
                    GError *error)
{
    gpointer  self;
    Private  *priv;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    release_client (priv->device, &priv->imsa);
    mm_obj_warn (self, "no access to the IMS status: %s", error->message);
    g_error_free (error);
    ensure_ims (task);
}

static void
imsa_bind_ready (QmiClientImsa *client,
                 GAsyncResult  *res,
                 GTask         *task)
{
    g_autoptr(QmiMessageImsaBindOutput)  output = NULL;
    GError                              *error = NULL;

    output = qmi_client_imsa_bind_finish (client, res, &error);
    if (!output || !qmi_message_imsa_bind_output_get_result (output, &error)) {
        imsa_client_failed (task, error);
        return;
    }
    ensure_ims (task);
}

static void
imsa_allocate_ready (QmiDevice    *device,
                     GAsyncResult *res,
                     GTask        *task)
{
    g_autoptr(QmiMessageImsaBindInput)  input = NULL;
    gpointer                            self;
    Private                            *priv;
    GError                             *error = NULL;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    priv->imsa = qmi_device_allocate_client_finish (device, res, &error);
    if (!priv->imsa) {
        imsa_client_failed (task, error);
        return;
    }

    input = qmi_message_imsa_bind_input_new ();
    qmi_message_imsa_bind_input_set_binding (input, get_subscription_index (self), NULL);
    qmi_client_imsa_bind (QMI_CLIENT_IMSA (priv->imsa), input, 5, NULL, (GAsyncReadyCallback) imsa_bind_ready, task);
}

static void
ensure_imsa (GTask *task)
{
    Private *priv;

    priv = get_private (g_task_get_source_object (task));
    if (priv->imsa) {
        ensure_ims (task);
        return;
    }
    qmi_device_allocate_client (priv->device, QMI_SERVICE_IMSA, QMI_CID_NONE, 10, NULL,
                                (GAsyncReadyCallback) imsa_allocate_ready, task);
}

static void
pdc_allocate_ready (QmiDevice    *device,
                    GAsyncResult *res,
                    GTask        *task)
{
    Private *priv;
    GError  *error = NULL;

    priv = get_private (g_task_get_source_object (task));
    priv->pdc = qmi_device_allocate_client_finish (device, res, &error);
    if (!priv->pdc) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    ensure_imsa (task);
}

static void
ensure_clients (gpointer             self,
                GAsyncReadyCallback  callback,
                gpointer             user_data)
{
    Private   *priv;
    MMPortQmi *port;
    GTask     *task;

    task = g_task_new (self, NULL, callback, user_data);
    priv = get_private (self);
    port = mm_broadband_modem_qmi_peek_port_qmi (MM_BROADBAND_MODEM_QMI (self));
    if (!priv->device && port && mm_port_qmi_peek_device (port))
        priv->device = g_object_ref (mm_port_qmi_peek_device (port));
    if (!priv->device) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_WRONG_STATE, "no open QMI port");
        g_object_unref (task);
        return;
    }
    if (priv->pdc) {
        ensure_imsa (task);
        return;
    }
    qmi_device_allocate_client (priv->device, QMI_SERVICE_PDC, QMI_CID_NONE, 10, NULL,
                                (GAsyncReadyCallback) pdc_allocate_ready, task);
}

/*****************************************************************************/
/* PDC requests: the answer comes as an indication after the reply */

typedef struct {
    MMPortQmi  *port;
    QmiDevice  *device;
    QmiMessage *request;
    guint32     token;
    gulong      indication_id;
    guint       timeout_id;
} PdcContext;

static void
pdc_context_stop (PdcContext *ctx)
{
    if (ctx->indication_id)
        g_signal_handler_disconnect (ctx->device, ctx->indication_id);
    ctx->indication_id = 0;
    if (ctx->timeout_id)
        g_source_remove (ctx->timeout_id);
    ctx->timeout_id = 0;
}

static void
pdc_context_free (PdcContext *ctx)
{
    pdc_context_stop (ctx);
    qmi_message_unref (ctx->request);
    g_object_unref (ctx->device);
    g_object_unref (ctx->port);
    g_slice_free (PdcContext, ctx);
}

static QmiMessage *
pdc_request_finish (gpointer       self,
                    GAsyncResult  *res,
                    GError       **error)
{
    return g_task_propagate_pointer (G_TASK (res), error);
}

static void
write_u32 (QmiMessage *message,
           guint8      type,
           guint32     value)
{
    gsize tlv;

    tlv = qmi_message_tlv_write_init (message, type, NULL);
    qmi_message_tlv_write_guint32 (message, QMI_ENDIAN_LITTLE, value, NULL);
    qmi_message_tlv_write_complete (message, tlv, NULL);
}

static void
pdc_indication_cb (QmiDevice  *device,
                   QmiMessage *message,
                   GTask      *task)
{
    Private    *priv;
    PdcContext *ctx;
    GError     *error = NULL;
    gsize       offset = 0;
    gsize       init_offset;
    guint32     token;
    guint16     result = 0;

    priv = get_private (g_task_get_source_object (task));
    ctx  = g_task_get_task_data (task);
    if (qmi_message_get_service (message) != QMI_SERVICE_PDC ||
        qmi_message_get_client_id (message) != qmi_client_get_cid (priv->pdc) ||
        qmi_message_get_message_id (message) != qmi_message_get_message_id (ctx->request))
        return;

    /* A late answer to an earlier request */
    init_offset = qmi_message_tlv_read_init (message, PDC_TLV_TOKEN, NULL, NULL);
    if (init_offset && qmi_message_tlv_read_guint32 (message, init_offset, &offset, QMI_ENDIAN_LITTLE, &token, NULL) &&
        token != ctx->token)
        return;
    offset = 0;

    pdc_context_stop (ctx);
    init_offset = qmi_message_tlv_read_init (message, PDC_IND_TLV_RESULT, NULL, &error);
    if (!init_offset ||
        !qmi_message_tlv_read_guint16 (message, init_offset, &offset, QMI_ENDIAN_LITTLE, &result, &error))
        g_task_return_error (task, error);
    else if (result && result != QMI_PROTOCOL_ERROR_NO_EFFECT)
        g_task_return_new_error (task, QMI_PROTOCOL_ERROR, (gint) result, "QMI protocol error (%u): '%s'",
                                 result, qmi_protocol_error_get_string ((QmiProtocolError) result));
    else
        g_task_return_pointer (task, qmi_message_ref (message), (GDestroyNotify) qmi_message_unref);
    g_object_unref (task);
}

static gboolean
pdc_timeout_cb (GTask *task)
{
    PdcContext *ctx;

    ctx = g_task_get_task_data (task);
    ctx->timeout_id = 0;
    pdc_context_stop (ctx);
    g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_TIMEOUT, "no answer about the modem configuration");
    g_object_unref (task);
    return G_SOURCE_REMOVE;
}

static void
pdc_reply_ready (MMPortQmi    *port,
                 GAsyncResult *res,
                 GTask        *task)
{
    g_autoptr(QmiMessage)  reply = NULL;
    PdcContext            *ctx;
    GError                *error = NULL;

    ctx = g_task_get_task_data (task);
    reply = mm_port_qmi_command_finish (port, res, &error);
    /* With an error there is no indication */
    if (!reply && ctx->indication_id) {
        pdc_context_stop (ctx);
        g_task_return_error (task, error);
        g_object_unref (task);
    } else
        g_clear_error (&error);
    /* reference of the reply */
    g_object_unref (task);
}

/* Takes the message */
static void
pdc_request (gpointer             self,
             QmiMessage          *request,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    Private    *priv;
    PdcContext *ctx;
    GTask      *task;

    priv = get_private (self);
    task = g_task_new (self, NULL, callback, user_data);

    ctx = g_slice_new0 (PdcContext);
    ctx->port = g_object_ref (mm_broadband_modem_qmi_peek_port_qmi (MM_BROADBAND_MODEM_QMI (self)));
    ctx->device = g_object_ref (priv->device);
    ctx->request = request;
    g_task_set_task_data (task, ctx, (GDestroyNotify) pdc_context_free);

    ctx->token = ++priv->token;
    write_u32 (request, PDC_TLV_TOKEN, ctx->token);
    ctx->indication_id = g_signal_connect (ctx->device, QMI_DEVICE_SIGNAL_INDICATION, G_CALLBACK (pdc_indication_cb), task);
    ctx->timeout_id = g_timeout_add_seconds (PDC_TIMEOUT_SECS, (GSourceFunc) pdc_timeout_cb, task);
    mm_port_qmi_command (ctx->port, request, PDC_TIMEOUT_SECS, NULL, (GAsyncReadyCallback) pdc_reply_ready, g_object_ref (task));
}

/* An identifier in a message: its length in one byte, then its bytes */
static GBytes *
read_identifier (QmiMessage  *message,
                 gsize        init_offset,
                 gsize       *offset,
                 GError     **error)
{
    g_autoptr(GByteArray) id = NULL;
    guint8                length;
    guint                 i;

    if (!qmi_message_tlv_read_guint8 (message, init_offset, offset, &length, error))
        return NULL;
    id = g_byte_array_new ();
    for (i = 0; i < length; i++) {
        guint8 byte;

        if (!qmi_message_tlv_read_guint8 (message, init_offset, offset, &byte, error))
            return NULL;
        g_byte_array_append (id, &byte, 1);
    }
    return g_byte_array_free_to_bytes (g_steal_pointer (&id));
}

static void
write_type_and_identifier (QmiMessage *message,
                           GBytes     *id)
{
    const guint8 *data;
    gsize         length;
    gsize         tlv;
    gsize         i;

    data = g_bytes_get_data (id, &length);
    tlv = qmi_message_tlv_write_init (message, PDC_TLV_TYPE, NULL);
    qmi_message_tlv_write_guint32 (message, QMI_ENDIAN_LITTLE, PDC_TYPE_SOFTWARE, NULL);
    qmi_message_tlv_write_guint8 (message, (guint8) length, NULL);
    for (i = 0; i < length; i++)
        qmi_message_tlv_write_guint8 (message, data[i], NULL);
    qmi_message_tlv_write_complete (message, tlv, NULL);
}

/*****************************************************************************/
/* Calls on either SIM: a change ends the ones of this SIM and may disturb the radio for the other one. They may begin at any
 * time, so this is checked right before each change. */

static void reinit_when_possible (gpointer self);

static void
call_is_running (MMBaseCall *call,
                 gboolean   *running)
{
    MMCallState state;

    state = mm_base_call_get_state (call);
    if (state != MM_CALL_STATE_UNKNOWN && state != MM_CALL_STATE_TERMINATED)
        *running = TRUE;
}

/* The call lists of this modem object and of the one for the other SIM, as far as they exist */
static gboolean
get_calls (gpointer    self,
           MMCallList *calls[2])
{
    MMBroadbandModemQmiQcomSoc *sibling;
    gboolean                    running = FALSE;
    guint                       i;

    calls[0] = calls[1] = NULL;
    g_object_get (self, MM_IFACE_MODEM_VOICE_CALL_LIST, &calls[0], NULL);
    sibling = mm_broadband_modem_qmi_qcom_soc_peek_sibling (MM_BROADBAND_MODEM_QMI_QCOM_SOC (self));
    if (sibling)
        g_object_get (sibling, MM_IFACE_MODEM_VOICE_CALL_LIST, &calls[1], NULL);
    for (i = 0; i < 2; i++) {
        if (calls[i])
            mm_call_list_foreach (calls[i], (MMCallListForeachFunc) call_is_running, &running);
    }
    return running;
}

static gboolean
reinit_idle_cb (gpointer self)
{
    if (get_private (self)->reinit == REINIT_WAITS && mm_base_modem_get_valid (MM_BASE_MODEM (self)))
        reinit_when_possible (self);
    return G_SOURCE_REMOVE;
}

static void
calls_changed (gpointer self)
{
    MMCallList *calls[2];
    Private    *priv;
    gboolean    running;

    priv = get_private (self);
    running = get_calls (self, calls);
    g_clear_object (&calls[0]);
    g_clear_object (&calls[1]);
    if (running)
        return;
    /* Not inside the signal of the call that ended */
    if (priv->reinit == REINIT_WAITS)
        g_idle_add_full (G_PRIORITY_DEFAULT_IDLE, reinit_idle_cb, g_object_ref (self), g_object_unref);
    if (priv->waiting) {
        priv->waiting = FALSE;
        mm_iface_modem_ims_retry_desired (MM_IFACE_MODEM_IMS (self));
    }
}

static void
call_watch (MMBaseCall *call,
            gpointer    self)
{
    g_signal_handlers_disconnect_by_func (call, calls_changed, self);
    g_signal_connect_object (call, "state-changed", G_CALLBACK (calls_changed), self,
                             G_CONNECT_SWAPPED | G_CONNECT_AFTER);
}

static void
call_added (MMCallList  *calls,
            const gchar *path,
            gpointer     self)
{
    Private *priv;

    priv = get_private (self);
    if (priv->waiting || priv->reinit == REINIT_WAITS)
        call_watch (mm_call_list_get_call (calls, path), self);
}

/* FALSE if there is no call. Otherwise calls_changed() goes on after the last one. */
static gboolean
watch_calls (gpointer self)
{
    MMCallList *calls[2];
    gboolean    running;
    guint       i;

    running = get_calls (self, calls);
    for (i = 0; i < 2; i++) {
        if (running && calls[i]) {
            mm_call_list_foreach (calls[i], (MMCallListForeachFunc) call_watch, self);
            g_signal_handlers_disconnect_by_func (calls[i], call_added, self);
            g_signal_handlers_disconnect_by_func (calls[i], calls_changed, self);
            g_signal_connect_object (calls[i], MM_CALL_ADDED, G_CALLBACK (call_added), self, 0);
            g_signal_connect_object (calls[i], MM_CALL_DELETED, G_CALLBACK (calls_changed), self, G_CONNECT_SWAPPED);
        }
        g_clear_object (&calls[i]);
    }
    return running;
}

/* Ends the task if there is a call: the wish is put into force after it */
static gboolean
retry_after_calls (GTask *task)
{
    gpointer self;

    self = g_task_get_source_object (task);
    if (!watch_calls (self))
        return FALSE;
    get_private (self)->waiting = TRUE;
    g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "there is a call");
    g_object_unref (task);
    return TRUE;
}

gboolean
mm_ims_qcom_soc_has_wifi_calling (MMBroadbandModemQmiQcomSoc *self)
{
    return get_private (self)->ims != NULL && model_offers_wifi_calling (self);
}

/*****************************************************************************/
/* Bring the modem configuration in line with the wish. It is the same one for voice over LTE and Wi-Fi calling.
 *
 * Only what differs is written. A modem configuration that is not from the file stays while both are off, and so does the
 * one for the network of the SIM card, where voice over LTE is off with a setting: the modem has no more answers for the
 * IMS status after a few changes of its configuration, until it restarts. */

typedef enum {
    APPLY_STEP_FIRST,
    APPLY_STEP_GET_ACTIVE,
    APPLY_STEP_GET_ACTIVE_NAME,
    APPLY_STEP_CHECK,
    APPLY_STEP_LIST,
    APPLY_STEP_FIND,
    APPLY_STEP_LOAD_ATTACH,
    APPLY_STEP_SELECT,
    APPLY_STEP_ACTIVATE,
    APPLY_STEP_VERIFY,
    APPLY_STEP_VERIFY_NAME,
    APPLY_STEP_LOAD_NEW_ATTACH,
    APPLY_STEP_SET_ATTACH,
    APPLY_STEP_IMS_PROFILE,
    APPLY_STEP_LAST
} ApplyStep;

typedef struct {
    ApplyStep            step;
    GKeyFile            *networks;
    gchar               *card_network;  /* group of the file, NULL if it has none for the SIM card */
    gchar               *network;       /* the same, NULL if nothing is wanted */
    gchar               *wanted;        /* configuration */
    GBytes              *active_id;     /* NULL without one */
    gchar               *active;
    GPtrArray           *ids;
    guint                ids_i;
    MMBearerProperties  *attach;
    MMBearerProperties  *new_attach;
    gboolean             changed;
} ApplyContext;

static void
apply_context_free (ApplyContext *ctx)
{
    g_clear_pointer (&ctx->networks, g_key_file_unref);
    g_clear_pointer (&ctx->active_id, g_bytes_unref);
    g_clear_pointer (&ctx->ids, g_ptr_array_unref);
    g_clear_object (&ctx->attach);
    g_clear_object (&ctx->new_attach);
    g_free (ctx->card_network);
    g_free (ctx->network);
    g_free (ctx->wanted);
    g_free (ctx->active);
    g_slice_free (ApplyContext, ctx);
}

/* Whether the configuration has been changed */
static gboolean
apply_finish (gpointer       self,
              GAsyncResult  *res,
              gboolean      *changed,
              GError       **error)
{
    gssize value;

    value = g_task_propagate_int (G_TASK (res), error);
    if (value < 0)
        return FALSE;
    *changed = (value == 1);
    return TRUE;
}

static void apply_step (GTask *task);

static void
apply_next (GTask *task)
{
    ApplyContext *ctx;

    ctx = g_task_get_task_data (task);
    ctx->step++;
    apply_step (task);
}

static void
apply_failed (GTask       *task,
              GError      *error,
              const gchar *prefix)
{
    g_prefix_error (&error, "%s: ", prefix);
    g_task_return_error (task, error);
    g_object_unref (task);
}

static void
ims_profile_set_ready (MMIfaceModem3gppProfileManager *self,
                       GAsyncResult                   *res,
                       GTask                          *task)
{
    g_autoptr(MM3gppProfile)  stored = NULL;
    GError                   *error = NULL;

    stored = mm_iface_modem_3gpp_profile_manager_set_profile_finish (self, res, &error);
    if (!stored) {
        apply_failed (task, error, "couldn't change the IMS profile");
        return;
    }
    apply_next (task);
}

static void
ims_profile_list_ready (MMIfaceModem3gppProfileManager *self,
                        GAsyncResult                   *res,
                        GTask                          *task)
{
    g_autoptr(GError)  type_error = NULL;
    g_autofree gchar  *type_name = NULL;
    ApplyContext      *ctx;
    GError            *error = NULL;
    GList             *profiles = NULL;
    GList             *l;
    MM3gppProfile     *ims = NULL;
    MMBearerIpFamily   type;

    ctx = g_task_get_task_data (task);
    if (!mm_iface_modem_3gpp_profile_manager_list_profiles_finish (self, res, &profiles, &error)) {
        apply_failed (task, error, "couldn't read the profiles");
        return;
    }
    for (l = profiles; l && !ims; l = g_list_next (l)) {
        const gchar *apn;

        apn = mm_3gpp_profile_get_apn (MM_3GPP_PROFILE (l->data));
        if (apn && !g_ascii_strcasecmp (apn, IMS_APN))
            ims = g_object_ref (l->data);
    }
    g_list_free_full (profiles, g_object_unref);

    type_name = g_key_file_get_string (ctx->networks, ctx->network, KEY_IP_TYPE, NULL);
    type = mm_common_get_ip_type_from_string (type_name, &type_error);
    if (type_error) {
        mm_obj_warn (self, "IP type of the IMS profile: %s", type_error->message);
        g_clear_object (&ims);
    } else if (!ims)
        mm_obj_warn (self, "the modem configuration '%s' has no IMS profile", ctx->wanted);

    if (!ims || mm_3gpp_profile_get_ip_type (ims) == type) {
        g_clear_object (&ims);
        apply_next (task);
        return;
    }
    mm_obj_info (self, "IMS profile: IP type %s", type_name);
    mm_3gpp_profile_set_ip_type (ims, type);
    mm_iface_modem_3gpp_profile_manager_set_profile (self, ims, "profile-id", TRUE,
                                                     (GAsyncReadyCallback) ims_profile_set_ready, task);
    g_object_unref (ims);
}

static void
set_attach_ready (MMIfaceModem3gpp *self,
                  GAsyncResult     *res,
                  GTask            *task)
{
    g_autoptr(GError) error = NULL;

    /* Whoever connects sets it again */
    if (!MM_IFACE_MODEM_3GPP_GET_IFACE (self)->set_initial_eps_bearer_settings_finish (self, res, &error))
        mm_obj_warn (self, "couldn't restore the initial EPS bearer settings: %s", error->message);
    apply_next (task);
}

static void
load_attach_ready (MMIfaceModem3gpp *self,
                   GAsyncResult     *res,
                   GTask            *task)
{
    g_autoptr(GError)   error = NULL;
    ApplyContext       *ctx;
    MMBearerProperties *properties;

    ctx = g_task_get_task_data (task);
    properties = MM_IFACE_MODEM_3GPP_GET_IFACE (self)->load_initial_eps_bearer_settings_finish (self, res, &error);
    if (!properties)
        mm_obj_dbg (self, "couldn't load the initial EPS bearer settings: %s", error->message);
    if (ctx->step == APPLY_STEP_LOAD_ATTACH)
        ctx->attach = properties;
    else
        ctx->new_attach = properties;
    apply_next (task);
}

static void
change_ready (gpointer      self,
              GAsyncResult *res,
              GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    ApplyContext          *ctx;
    GError                *error = NULL;

    ctx = g_task_get_task_data (task);
    indication = pdc_request_finish (self, res, &error);
    if (!indication) {
        g_autofree gchar *prefix = NULL;

        prefix = g_strdup_printf ("couldn't select the modem configuration '%s'", ctx->wanted);
        apply_failed (task, error, prefix);
        return;
    }
    apply_next (task);
}

static gchar *
read_name (QmiMessage *indication)
{
    g_autofree gchar *name = NULL;
    gsize             offset = 0;
    gsize             init_offset;

    init_offset = qmi_message_tlv_read_init (indication, PDC_GET_INFO_IND_TLV_NAME, NULL, NULL);
    if (!init_offset ||
        !qmi_message_tlv_read_string (indication, init_offset, &offset, 1, 0, &name, NULL))
        return NULL;
    return g_steal_pointer (&name);
}

static void
find_ready (gpointer      self,
            GAsyncResult *res,
            GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    g_autofree gchar      *name = NULL;
    ApplyContext          *ctx;

    ctx = g_task_get_task_data (task);
    /* One that cannot be read is not the one */
    indication = pdc_request_finish (self, res, NULL);
    if (indication)
        name = read_name (indication);
    if (!g_strcmp0 (name, ctx->wanted)) {
        apply_next (task);
        return;
    }
    ctx->ids_i++;
    apply_step (task);
}

static void
list_ready (gpointer      self,
            GAsyncResult *res,
            GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    ApplyContext          *ctx;
    GError                *error = NULL;
    gsize                  offset = 0;
    gsize                  init_offset;
    guint8                 n;

    ctx = g_task_get_task_data (task);
    indication = pdc_request_finish (self, res, &error);
    if (indication &&
        (init_offset = qmi_message_tlv_read_init (indication, PDC_LIST_IND_TLV_CONFIGS, NULL, &error)) &&
        qmi_message_tlv_read_guint8 (indication, init_offset, &offset, &n, &error)) {
        ctx->ids = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
        for (; n && !error; n--) {
            guint32  type;
            GBytes  *id;

            if (!qmi_message_tlv_read_guint32 (indication, init_offset, &offset, QMI_ENDIAN_LITTLE, &type, &error))
                break;
            id = read_identifier (indication, init_offset, &offset, &error);
            if (id)
                g_ptr_array_add (ctx->ids, id);
        }
    }
    if (error) {
        apply_failed (task, error, "couldn't list the modem configurations");
        return;
    }
    apply_next (task);
}

static void
active_name_ready (gpointer      self,
                   GAsyncResult *res,
                   GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    ApplyContext          *ctx;
    GError                *error = NULL;

    ctx = g_task_get_task_data (task);
    indication = pdc_request_finish (self, res, &error);
    if (!indication) {
        apply_failed (task, error, "couldn't read the active modem configuration");
        return;
    }
    ctx->active = read_name (indication);
    apply_next (task);
}

static void
get_active_ready (gpointer      self,
                  GAsyncResult *res,
                  GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    g_autoptr(GBytes)      previous = NULL;
    ApplyContext          *ctx;
    GError                *error = NULL;
    gsize                  offset = 0;
    gsize                  init_offset;

    ctx = g_task_get_task_data (task);
    previous = g_steal_pointer (&ctx->active_id);
    indication = pdc_request_finish (self, res, &error);
    /* The second subscription has none until one is selected */
    if (g_error_matches (error, QMI_PROTOCOL_ERROR, QMI_PROTOCOL_ERROR_NOT_PROVISIONED))
        g_clear_error (&error);
    if (error) {
        apply_failed (task, error, "couldn't get the active modem configuration");
        return;
    }
    if (indication) {
        init_offset = qmi_message_tlv_read_init (indication, PDC_GET_SELECTED_IND_TLV_ACTIVE, NULL, NULL);
        if (init_offset)
            ctx->active_id = read_identifier (indication, init_offset, &offset, NULL);
    }
    if (ctx->step == APPLY_STEP_VERIFY) {
        if (!ctx->active_id || !g_bytes_equal (ctx->active_id, g_ptr_array_index (ctx->ids, ctx->ids_i))) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                     "the modem did not change to the configuration '%s'", ctx->wanted);
            g_object_unref (task);
            return;
        }
    }
    apply_next (task);
}

static void
new_name_ready (gpointer      self,
                GAsyncResult *res,
                GTask        *task)
{
    g_autoptr(QmiMessage)  indication = NULL;
    g_autoptr(GError)      error = NULL;
    g_autofree gchar      *name = NULL;
    ApplyContext          *ctx;

    ctx = g_task_get_task_data (task);
    indication = pdc_request_finish (self, res, &error);
    if (!indication)
        mm_obj_warn (self, "couldn't read the name of the new modem configuration: %s", error->message);
    else {
        name = read_name (indication);
        if (g_strcmp0 (name, ctx->wanted)) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED,
                                     "the modem has the configuration '%s' now instead of '%s'", name ? name : "", ctx->wanted);
            g_object_unref (task);
            return;
        }
    }
    ctx->changed = TRUE;
    mm_obj_msg (self, "modem configuration '%s' active, was '%s'", ctx->wanted, ctx->active ? ctx->active : "none");
    apply_next (task);
}

static void
get_active (gpointer  self,
            GTask    *task)
{
    QmiMessage *request;

    request = mm_port_qmi_message_new (get_private (self)->pdc, PDC_GET_SELECTED);
    write_u32 (request, PDC_TLV_TYPE, PDC_TYPE_SOFTWARE);
    write_u32 (request, PDC_GET_SELECTED_TLV_SUBS, get_subscription_index (self));
    pdc_request (self, request, (GAsyncReadyCallback) get_active_ready, task);
}

static void
get_info (gpointer             self,
          GBytes              *id,
          GAsyncReadyCallback  callback,
          GTask               *task)
{
    QmiMessage *request;

    request = mm_port_qmi_message_new (get_private (self)->pdc, PDC_GET_INFO);
    write_type_and_identifier (request, id);
    pdc_request (self, request, callback, task);
}

static void
load_attach (gpointer  self,
             GTask    *task)
{
    MMIfaceModem3gppInterface *iface;

    iface = MM_IFACE_MODEM_3GPP_GET_IFACE (self);
    iface->load_initial_eps_bearer_settings (MM_IFACE_MODEM_3GPP (self), (GAsyncReadyCallback) load_attach_ready, task);
}

static void
apply_step (GTask *task)
{
    gpointer      self;
    Private      *priv;
    ApplyContext *ctx;
    QmiMessage   *request;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    ctx  = g_task_get_task_data (task);

    switch (ctx->step) {
    case APPLY_STEP_FIRST:
        ctx->step++;
        /* fall through */

    case APPLY_STEP_GET_ACTIVE:
        get_active (self, task);
        return;

    case APPLY_STEP_GET_ACTIVE_NAME:
        if (ctx->active_id) {
            get_info (self, ctx->active_id, (GAsyncReadyCallback) active_name_ready, task);
            return;
        }
        ctx->step++;
        /* fall through */

    case APPLY_STEP_CHECK:
        priv->network_config = ctx->network ||
            (priv->ims && has_config (ctx->networks, ctx->card_network, ctx->active));
        if (ctx->network)
            ctx->wanted = g_key_file_get_string (ctx->networks, ctx->network, KEY_CONFIG, NULL);
        else if (!priv->network_config && ctx->active && is_network_config (ctx->networks, ctx->active))
            ctx->wanted = g_key_file_get_string (ctx->networks, GROUP_DEFAULT, KEY_CONFIG, NULL);
        else {
            ctx->step = APPLY_STEP_LAST;
            apply_step (task);
            return;
        }
        if (!ctx->wanted) {
            g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_INVALID_ARGS,
                                     "no modem configuration given for '%s'", ctx->network ? ctx->network : GROUP_DEFAULT);
            g_object_unref (task);
            return;
        }
        if (!g_strcmp0 (ctx->active, ctx->wanted)) {
            mm_obj_dbg (self, "modem configuration '%s' already active", ctx->wanted);
            ctx->step = APPLY_STEP_IMS_PROFILE;
            apply_step (task);
            return;
        }
        if (retry_after_calls (task))
            return;
        ctx->step++;
        /* fall through */

    case APPLY_STEP_LIST:
        request = mm_port_qmi_message_new (priv->pdc, PDC_LIST);
        write_u32 (request, PDC_LIST_TLV_TYPE, PDC_TYPE_SOFTWARE);
        pdc_request (self, request, (GAsyncReadyCallback) list_ready, task);
        return;

    case APPLY_STEP_FIND:
        if (ctx->ids_i < ctx->ids->len) {
            get_info (self, g_ptr_array_index (ctx->ids, ctx->ids_i), (GAsyncReadyCallback) find_ready, task);
            return;
        }
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_NOT_FOUND,
                                 "the modem has no configuration '%s'", ctx->wanted);
        g_object_unref (task);
        return;

    /* A configuration brings its own profiles, also the one the modem attaches with */
    case APPLY_STEP_LOAD_ATTACH:
        load_attach (self, task);
        return;

    case APPLY_STEP_LOAD_NEW_ATTACH:
        mm_broadband_modem_qmi_forget_attach_pdn (MM_BROADBAND_MODEM_QMI (self));
        load_attach (self, task);
        return;

    case APPLY_STEP_SELECT:
        if (retry_after_calls (task))
            return;
        request = mm_port_qmi_message_new (priv->pdc, PDC_SET_SELECTED);
        write_type_and_identifier (request, g_ptr_array_index (ctx->ids, ctx->ids_i));
        write_u32 (request, PDC_SET_SELECTED_TLV_SUBS, get_subscription_index (self));
        pdc_request (self, request, (GAsyncReadyCallback) change_ready, task);
        return;

    case APPLY_STEP_ACTIVATE:
        if (retry_after_calls (task))
            return;
        request = mm_port_qmi_message_new (priv->pdc, PDC_ACTIVATE);
        write_u32 (request, PDC_TLV_TYPE, PDC_TYPE_SOFTWARE);
        write_u32 (request, PDC_ACTIVATE_TLV_SUBS, get_subscription_index (self));
        pdc_request (self, request, (GAsyncReadyCallback) change_ready, task);
        return;

    case APPLY_STEP_VERIFY:
        get_active (self, task);
        return;

    case APPLY_STEP_VERIFY_NAME:
        get_info (self, ctx->active_id, (GAsyncReadyCallback) new_name_ready, task);
        return;

    case APPLY_STEP_SET_ATTACH: {
        const gchar *apn;

        apn = ctx->attach ? mm_bearer_properties_get_apn (ctx->attach) : NULL;
        if (apn && apn[0] && ctx->new_attach && g_strcmp0 (apn, mm_bearer_properties_get_apn (ctx->new_attach))) {
            MM_IFACE_MODEM_3GPP_GET_IFACE (self)->set_initial_eps_bearer_settings (
                MM_IFACE_MODEM_3GPP (self), ctx->attach, (GAsyncReadyCallback) set_attach_ready, task);
            return;
        }
        ctx->step++;
    }   /* fall through */

    case APPLY_STEP_IMS_PROFILE:
        if (ctx->network && g_key_file_has_key (ctx->networks, ctx->network, KEY_IP_TYPE, NULL)) {
            mm_iface_modem_3gpp_profile_manager_list_profiles (MM_IFACE_MODEM_3GPP_PROFILE_MANAGER (self),
                                                               (GAsyncReadyCallback) ims_profile_list_ready, task);
            return;
        }
        ctx->step++;
        /* fall through */

    case APPLY_STEP_LAST:
        g_task_return_int (task, ctx->changed ? 1 : 0);
        g_object_unref (task);
        return;

    default:
        g_assert_not_reached ();
    }
}

static void
apply_clients_ready (gpointer      self,
                     GAsyncResult *res,
                     GTask        *task)
{
    GError *error = NULL;

    if (!ensure_clients_finish (self, res, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    apply_step (task);
}

static void
apply (gpointer             self,
       const gchar         *imsi,
       gboolean             volte,
       gboolean             vowifi,
       GAsyncReadyCallback  callback,
       gpointer             user_data)
{
    QmiImsCallModePreference  preference;
    ApplyContext             *ctx;
    GTask                    *task;
    GError                   *error = NULL;

    task = g_task_new (self, NULL, callback, user_data);
    ctx = g_slice_new0 (ApplyContext);
    g_task_set_task_data (task, ctx, (GDestroyNotify) apply_context_free);

    get_private (self)->waiting = FALSE;
    ctx->networks = load_networks (&error);
    if (!ctx->networks) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    ctx->card_network = find_network (ctx->networks, imsi);
    if (volte || vowifi)
        ctx->network = g_strdup (ctx->card_network);
    if (!volte && !network_has_wifi_calling (ctx->networks, ctx->network, &preference))
        g_clear_pointer (&ctx->network, g_free);
    ensure_clients (self, (GAsyncReadyCallback) apply_clients_ready, task);
}

/*****************************************************************************/
/* Before the modem is enabled */

gboolean
mm_ims_qcom_soc_setup_finish (MMBroadbandModemQmiQcomSoc  *self,
                              GAsyncResult                *res,
                              GError                     **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
setup_power_low_ready (MMIfaceModem *self,
                       GAsyncResult *res,
                       GTask        *task)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_set_power_state_finish (self, res, NULL, &error))
        mm_obj_warn (self, "couldn't switch the radio off for the new configuration: %s", error->message);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
setup_apply_ready (gpointer      self,
                   GAsyncResult *res,
                   GTask        *task)
{
    gboolean  changed = FALSE;
    GError   *error = NULL;

    /* With a call it is done later, by set_desired() */
    if (!apply_finish (self, res, &changed, &error) && !g_error_matches (error, MM_CORE_ERROR, MM_CORE_ERROR_RETRY))
        g_task_return_error (task, error);
    else if (error) {
        g_clear_error (&error);
        g_task_return_boolean (task, TRUE);
    } else if (changed) {
        /* In full use when the modem goes online the next time, which is when it is enabled */
        mm_iface_modem_set_power_state (MM_IFACE_MODEM (self), MM_MODEM_POWER_STATE_LOW,
                                        (GAsyncReadyCallback) setup_power_low_ready, task);
        return;
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

void
mm_ims_qcom_soc_setup (MMBroadbandModemQmiQcomSoc *self,
                       const gchar                *imsi,
                       GAsyncReadyCallback         callback,
                       gpointer                    user_data)
{
    gboolean  offered[MM_IMS_ACCESS_N] = { FALSE };
    GTask    *task;

    task = g_task_new (self, NULL, callback, user_data);
    mm_ims_settings_load_model (mm_context_get_test_ims_root (), offered, self);
    if (!offered[MM_IMS_ACCESS_LTE] && !offered[MM_IMS_ACCESS_WLAN]) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    apply (self, imsi,
           mm_iface_modem_ims_get_desired (MM_IFACE_MODEM_IMS (self), MM_IMS_ACCESS_LTE),
           mm_iface_modem_ims_get_desired (MM_IFACE_MODEM_IMS (self), MM_IMS_ACCESS_WLAN),
           (GAsyncReadyCallback) setup_apply_ready, task);
}

/*****************************************************************************/
/* What the modem software can do */

static gboolean
check_support_finish (MMIfaceModemIms  *self,
                      GAsyncResult     *res,
                      gboolean         *volte,
                      gboolean         *vowifi,
                      GError          **error)
{
    *volte = g_task_propagate_boolean (G_TASK (res), error);
    *vowifi = *volte && mm_ims_qcom_soc_has_wifi_calling (MM_BROADBAND_MODEM_QMI_QCOM_SOC (self));
    return *volte;
}

static void
check_support_clients_ready (gpointer      self,
                             GAsyncResult *res,
                             GTask        *task)
{
    GError *error = NULL;

    if (!ensure_clients_finish (self, res, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
check_support (MMIfaceModemIms     *self,
               GAsyncReadyCallback  callback,
               gpointer             user_data)
{
    g_autoptr(GKeyFile)  networks = NULL;
    GTask               *task;
    GError              *error = NULL;

    task = g_task_new (self, NULL, callback, user_data);
    networks = load_networks (&error);
    if (!networks) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    ensure_clients (self, (GAsyncReadyCallback) check_support_clients_ready, task);
}

/*****************************************************************************/
/* The wish of the user
 *
 * Voice over LTE and Wi-Fi calling are settings of the modem that work at once, as long as its configuration is the one
 * for the network of the SIM card. The modem takes a new configuration into full use when it goes online, and then also resets its data path. So the
 * radio goes off and the modem object is made anew, as for another SIM card. */

static void
reinit_power_down_ready (MMIfaceModem *self,
                         GAsyncResult *res,
                         gpointer      unused)
{
    g_autoptr(GError) error = NULL;

    if (!mm_iface_modem_set_power_state_finish (self, res, NULL, &error))
        mm_obj_warn (self, "couldn't switch the radio off for the new configuration: %s", error->message);
    mm_base_modem_set_valid (MM_BASE_MODEM (self), FALSE);
    g_object_unref (self);
}

static void
reinit_disable_ready (MMBaseModem  *self,
                      GAsyncResult *res,
                      gpointer      unused)
{
    g_autoptr(GError) error = NULL;

    if (!mm_base_modem_disable_finish (self, res, &error))
        mm_obj_warn (self, "couldn't disable the modem for the new configuration: %s", error->message);
    mm_iface_modem_set_power_state (MM_IFACE_MODEM (self), MM_MODEM_POWER_STATE_LOW,
                                    (GAsyncReadyCallback) reinit_power_down_ready, NULL);
}

static void
reinit (MMBaseModem *self)
{
    mm_obj_msg (self, "the modem starts anew with this configuration");
    if (MM_IFACE_MODEM_GET_IFACE (self)->cleanup_sim_hot_swap)
        MM_IFACE_MODEM_GET_IFACE (self)->cleanup_sim_hot_swap (MM_IFACE_MODEM (self));
    mm_base_modem_set_reprobe (self, TRUE);
    mm_base_modem_disable (self,
                           MM_BASE_MODEM_OPERATION_LOCK_REQUIRED,
                           MM_BASE_MODEM_OPERATION_PRIORITY_OVERRIDE,
                           (GAsyncReadyCallback) reinit_disable_ready,
                           NULL);
    g_object_ref (self);
}

/* The new configuration is active, but the modem object can only be made anew without a call */
static void
reinit_when_possible (gpointer self)
{
    Private *priv;

    priv = get_private (self);
    if (watch_calls (self)) {
        if (priv->reinit != REINIT_WAITS)
            mm_obj_msg (self, "the modem starts anew with this configuration after the call");
        priv->reinit = REINIT_WAITS;
        return;
    }
    priv->reinit = REINIT_RUNS;
    reinit (MM_BASE_MODEM (self));
}

/* Ends the task if the modem object is to be made anew: the new one puts the wish into force */
static gboolean
return_for_reinit (GTask *task)
{
    switch (get_private (g_task_get_source_object (task))->reinit) {
    case REINIT_WAITS:
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_RETRY, "there is a call");
        break;
    case REINIT_RUNS:
        g_task_return_boolean (task, TRUE);
        break;
    case REINIT_NONE:
    default:
        return FALSE;
    }
    g_object_unref (task);
    return TRUE;
}

static gboolean
set_desired_finish (MMIfaceModemIms  *self,
                    GAsyncResult     *res,
                    GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

/* With Wi-Fi calling the modem makes its connections over the data interface, also before the
 * first one to the internet: that has to be set up for several connections by then. */

typedef struct {
    gboolean volte;
    gboolean vowifi;
} Wish;

static void
data_path_ready (MMPortQmi    *port,
                 GAsyncResult *res,
                 GTask        *task)
{
    GError *error = NULL;

    if (!mm_port_qmi_setup_data_format_finish (port, res, &error)) {
        g_prefix_error (&error, "couldn't set up the data interface for Wi-Fi calling: ");
        g_task_return_error (task, error);
    } else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
open_data_path (GTask *task)
{
    g_autoptr(MMPort)  data = NULL;
    MMBaseModem       *self;
    MMPortQmi         *port;
    Wish              *wish;

    self = g_task_get_source_object (task);
    wish = g_task_get_task_data (task);
    if (!wish->vowifi) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    data = mm_base_modem_get_best_data_port (self, MM_PORT_TYPE_NET);
    port = mm_broadband_modem_qmi_peek_port_qmi (MM_BROADBAND_MODEM_QMI (self));
    if (!data || !port) {
        g_task_return_new_error (task, MM_CORE_ERROR, MM_CORE_ERROR_FAILED, "no data interface for Wi-Fi calling");
        g_object_unref (task);
        return;
    }
    mm_port_qmi_setup_data_format (port, data, MM_PORT_QMI_SETUP_DATA_FORMAT_ACTION_SET_MULTIPLEX,
                                   (GAsyncReadyCallback) data_path_ready, task);
}

static void
write_u8 (QmiMessage *message,
          guint8      type,
          guint8      value)
{
    gsize tlv;

    tlv = qmi_message_tlv_write_init (message, type, NULL);
    qmi_message_tlv_write_guint8 (message, value, NULL);
    qmi_message_tlv_write_complete (message, tlv, NULL);
}

/* FALSE if the modem does not tell */
static gboolean
read_u8 (QmiMessage *message,
         guint8      type,
         guint8     *value)
{
    gsize offset = 0;
    gsize init_offset;

    init_offset = qmi_message_tlv_read_init (message, type, NULL, NULL);
    return init_offset && qmi_message_tlv_read_guint8 (message, init_offset, &offset, value, NULL);
}

static gboolean
read_u32 (QmiMessage *message,
          guint8      type,
          guint32    *value)
{
    gsize offset = 0;
    gsize init_offset;

    init_offset = qmi_message_tlv_read_init (message, type, NULL, NULL);
    return init_offset && qmi_message_tlv_read_guint32 (message, init_offset, &offset, QMI_ENDIAN_LITTLE, value, NULL);
}

static void
set_services_ready (MMPortQmi    *port,
                    GAsyncResult *res,
                    GTask        *task)
{
    g_autoptr(QmiMessage)  reply = NULL;
    GError                *error = NULL;

    reply = mm_port_qmi_command_finish (port, res, &error);
    if (!reply) {
        g_prefix_error (&error, "couldn't change the IMS settings: ");
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    open_data_path (task);
}

static void
get_services_enabled_ready (MMPortQmi    *port,
                            GAsyncResult *res,
                            GTask        *task)
{
    g_autoptr(QmiMessage)     reply = NULL;
    g_autoptr(QmiMessage)     request = NULL;
    g_autoptr(GKeyFile)       networks = NULL;
    g_autofree gchar         *imsi = NULL;
    g_autofree gchar         *network = NULL;
    gpointer                  self;
    Wish                     *wish;
    GError                   *error = NULL;
    QmiImsCallModePreference  wanted_preference = QMI_IMS_CALL_MODE_PREFERENCE_NONE;
    guint32                   preference = 0;
    guint8                    voice = 0;
    guint8                    wifi = 0;
    gboolean                  change_voice = FALSE;
    gboolean                  change_wifi = FALSE;
    gboolean                  change_preference = FALSE;

    self = g_task_get_source_object (task);
    wish = g_task_get_task_data (task);
    reply = mm_port_qmi_command_finish (port, res, &error);
    if (!reply) {
        /* So it is on a subscription without a configuration for IMS */
        if (!wish->vowifi) {
            mm_obj_dbg (self, "no IMS settings: %s", error->message);
            g_clear_error (&error);
            g_task_return_boolean (task, TRUE);
        } else {
            g_prefix_error (&error, "couldn't read the IMS settings: ");
            g_task_return_error (task, error);
        }
        g_object_unref (task);
        return;
    }

    networks = load_networks (NULL);
    imsi = dup_imsi (self);
    network = networks ? find_network (networks, imsi) : NULL;
    wish->vowifi = wish->vowifi && networks && network_has_wifi_calling (networks, network, &wanted_preference);

    request = mm_port_qmi_message_new (get_private (self)->ims, IMS_SET_SERVICES);
    if (model_offers_wifi_calling (self) &&
        (read_u8 (reply, IMS_GET_SERVICES_TLV_WIFI, &wifi) ? wifi != wish->vowifi : wish->vowifi)) {
        write_u8 (request, IMS_SET_SERVICES_TLV_WIFI, wish->vowifi);
        change_wifi = TRUE;
    }
    if (wish->vowifi &&
        (!read_u32 (reply, IMS_GET_SERVICES_TLV_PREFERENCE, &preference) || preference != wanted_preference)) {
        write_u32 (request, IMS_SET_SERVICES_TLV_PREFERENCE, wanted_preference);
        change_preference = TRUE;
    }
    /* Other configurations are left alone */
    if (get_private (self)->network_config &&
        read_u8 (reply, IMS_GET_SERVICES_TLV_VOICE, &voice) && voice != wish->volte) {
        write_u8 (request, IMS_SET_SERVICES_TLV_VOICE, wish->volte);
        change_voice = TRUE;
    }
    if (!change_voice && !change_wifi && !change_preference) {
        open_data_path (task);
        return;
    }
    if (retry_after_calls (task))
        return;
    if (change_wifi)
        mm_obj_msg (self, "Wi-Fi calling switched %s in the modem", wish->vowifi ? "on" : "off");
    if (change_voice)
        mm_obj_msg (self, "voice over LTE switched %s in the modem", wish->volte ? "on" : "off");
    mm_port_qmi_command (port, request, IMS_TIMEOUT_SECS, NULL, (GAsyncReadyCallback) set_services_ready, task);
}

static void
set_desired_apply_ready (gpointer      self,
                         GAsyncResult *res,
                         GTask        *task)
{
    g_autoptr(QmiMessage)  request = NULL;
    gboolean               changed = FALSE;
    GError                *error = NULL;

    if (!apply_finish (self, res, &changed, &error)) {
        g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    if (changed) {
        reinit_when_possible (self);
        return_for_reinit (task);
        return;
    }
    if (!get_private (self)->ims) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    request = mm_port_qmi_message_new (get_private (self)->ims, IMS_GET_SERVICES);
    mm_port_qmi_command (mm_broadband_modem_qmi_peek_port_qmi (MM_BROADBAND_MODEM_QMI (self)), request,
                         IMS_TIMEOUT_SECS, NULL, (GAsyncReadyCallback) get_services_enabled_ready, task);
}

static void
set_desired (MMIfaceModemIms     *self,
             gboolean             volte,
             gboolean             vowifi,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    g_autofree gchar *imsi = NULL;
    GTask            *task;
    Wish             *wish;

    task = g_task_new (self, NULL, callback, user_data);
    wish = g_new (Wish, 1);
    wish->volte = volte;
    wish->vowifi = vowifi;
    g_task_set_task_data (task, wish, g_free);

    /* The other modem object may have gone during its call, without a word about the end */
    if (get_private (self)->reinit == REINIT_WAITS)
        reinit_when_possible (self);
    if (return_for_reinit (task))
        return;
    imsi = dup_imsi (self);
    apply (self, imsi, volte, vowifi, (GAsyncReadyCallback) set_desired_apply_ready, task);
}

/*****************************************************************************/
/* Status */

static void
get_status (gpointer    self,
            MMImsStatus status[MM_IMS_ACCESS_N])
{
    g_autoptr(GKeyFile)       networks = NULL;
    g_autofree gchar         *imsi = NULL;
    g_autofree gchar         *network = NULL;
    QmiImsCallModePreference  preference;
    Private                  *priv;
    MMImsStatus              *lte;
    MMImsStatus              *wlan;
    guint                     i;

    priv = get_private (self);
    memset (status, 0, sizeof (MMImsStatus) * MM_IMS_ACCESS_N);
    lte = &status[MM_IMS_ACCESS_LTE];
    wlan = &status[MM_IMS_ACCESS_WLAN];

    imsi = dup_imsi (self);
    networks = load_networks (NULL);
    if (imsi && networks) {
        network = find_network (networks, imsi);
        lte->supported = network ? MM_IMS_YES : MM_IMS_NO;
        if (!network)
            lte->reason = MM_IMS_REASON_NOT_SUPPORTED;
        wlan->supported = network_has_wifi_calling (networks, network, &preference) ? MM_IMS_YES : MM_IMS_NO;
        if (wlan->supported == MM_IMS_NO)
            wlan->reason = MM_IMS_REASON_NOT_SUPPORTED;
    }

    if (!priv->registration_known)
        return;

    /* There is one registration, and the modem chooses the access. It names the access only once it is registered. */
    switch (priv->registration) {
    case QMI_IMSA_IMS_REGISTERED:
    case QMI_IMSA_IMS_LIMITED_REGISTERED:
        lte->registration = wlan->registration = MM_IMS_NO;
        if (priv->access_known && priv->access != QMI_IMSA_REGISTERED_WWAN)
            wlan->registration = MM_IMS_YES;
        else
            lte->registration = MM_IMS_YES;
        break;
    case QMI_IMSA_IMS_REGISTERING:
        lte->registration = wlan->registration = MM_IMS_PENDING;
        break;
    case QMI_IMSA_IMS_NOT_REGISTERED:
        for (i = 0; i < MM_IMS_ACCESS_N; i++) {
            status[i].registration = MM_IMS_NO;
            if (priv->registration_error && status[i].supported != MM_IMS_NO &&
                mm_iface_modem_ims_get_desired (MM_IFACE_MODEM_IMS (self), i))
                status[i].reason = MM_IMS_REASON_REGISTRATION_REJECTED;
        }
        break;
    default:
        break;
    }
    for (i = 0; priv->voice_known && i < MM_IMS_ACCESS_N; i++) {
        if (priv->voice == QMI_IMSA_SERVICE_AVAILABLE)
            status[i].voice = MM_IMS_YES;
        else if (priv->voice == QMI_IMSA_SERVICE_UNAVAILABLE)
            status[i].voice = MM_IMS_NO;
    }
}

static void
report_status (gpointer self)
{
    MMImsStatus status[MM_IMS_ACCESS_N];
    guint       i;

    get_status (self, status);
    for (i = 0; i < MM_IMS_ACCESS_N; i++)
        mm_iface_modem_ims_update_status (MM_IFACE_MODEM_IMS (self), i, &status[i]);
}

static void
registration_changed (QmiClientImsa                                      *client,
                      QmiIndicationImsaImsRegistrationStatusChangedOutput *output,
                      gpointer                                            self)
{
    Private *priv;

    priv = get_private (self);
    priv->registration_known = qmi_indication_imsa_ims_registration_status_changed_output_get_ims_registration_status (
        output, &priv->registration, NULL);
    priv->access_known = qmi_indication_imsa_ims_registration_status_changed_output_get_ims_registration_technology (
        output, &priv->access, NULL);
    priv->registration_error = 0;
    qmi_indication_imsa_ims_registration_status_changed_output_get_ims_registration_error_code (
        output, &priv->registration_error, NULL);
    report_status (self);
}

static void
services_changed (QmiClientImsa                                  *client,
                  QmiIndicationImsaImsServicesStatusChangedOutput *output,
                  gpointer                                        self)
{
    Private              *priv;
    QmiImsaServiceStatus  voice;

    priv = get_private (self);
    /* Only what changed is in the report */
    if (!qmi_indication_imsa_ims_services_status_changed_output_get_ims_voice_service_status (output, &voice, NULL))
        return;
    priv->voice = voice;
    priv->voice_known = TRUE;
    report_status (self);
}

static gboolean
load_status_finish (MMIfaceModemIms  *self,
                    GAsyncResult     *res,
                    MMImsStatus       status[MM_IMS_ACCESS_N],
                    GError          **error)
{
    if (!g_task_propagate_boolean (G_TASK (res), error))
        return FALSE;
    get_status (self, status);
    return TRUE;
}

static void
get_services_ready (QmiClientImsa *client,
                    GAsyncResult  *res,
                    GTask         *task)
{
    g_autoptr(QmiMessageImsaGetImsServicesStatusOutput)  output = NULL;
    g_autoptr(GError)                                    error = NULL;
    Private                                             *priv;

    priv = get_private (g_task_get_source_object (task));
    output = qmi_client_imsa_get_ims_services_status_finish (client, res, &error);
    priv->voice_known = output && qmi_message_imsa_get_ims_services_status_output_get_result (output, &error) &&
        qmi_message_imsa_get_ims_services_status_output_get_ims_voice_service_status (output, &priv->voice, NULL);
    g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
get_registration_ready (QmiClientImsa *client,
                        GAsyncResult  *res,
                        GTask         *task)
{
    g_autoptr(QmiMessageImsaGetImsRegistrationStatusOutput)  output = NULL;
    gpointer                                                 self;
    Private                                                 *priv;
    GError                                                  *error = NULL;

    self = g_task_get_source_object (task);
    priv = get_private (self);
    priv->registration_known = priv->access_known = priv->voice_known = FALSE;
    priv->registration_error = 0;

    output = qmi_client_imsa_get_ims_registration_status_finish (client, res, &error);
    if (!output || !qmi_message_imsa_get_ims_registration_status_output_get_result (output, &error)) {
        /* The IMS client does not run: nothing is known */
        if (g_error_matches (error, QMI_PROTOCOL_ERROR, QMI_PROTOCOL_ERROR_INVALID_OPERATION)) {
            g_clear_error (&error);
            g_task_return_boolean (task, TRUE);
        } else
            g_task_return_error (task, error);
        g_object_unref (task);
        return;
    }
    priv->registration_known = qmi_message_imsa_get_ims_registration_status_output_get_ims_registration_status (
        output, &priv->registration, NULL);
    priv->access_known = qmi_message_imsa_get_ims_registration_status_output_get_ims_registration_technology (
        output, &priv->access, NULL);
    qmi_message_imsa_get_ims_registration_status_output_get_ims_registration_error_code (
        output, &priv->registration_error, NULL);
    qmi_client_imsa_get_ims_services_status (client, NULL, 5, NULL, (GAsyncReadyCallback) get_services_ready, task);
}

static void
load_status (MMIfaceModemIms     *self,
             GAsyncReadyCallback  callback,
             gpointer             user_data)
{
    Private *priv;
    GTask   *task;

    task = g_task_new (self, NULL, callback, user_data);
    priv = get_private (self);
    /* The registration is not known, the rest is */
    if (!priv->imsa) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    qmi_client_imsa_get_ims_registration_status (QMI_CLIENT_IMSA (priv->imsa), NULL, 5, NULL,
                                                 (GAsyncReadyCallback) get_registration_ready, task);
}

/*****************************************************************************/
/* Reports */

static gboolean
unsolicited_events_finish (MMIfaceModemIms  *self,
                           GAsyncResult     *res,
                           GError          **error)
{
    return g_task_propagate_boolean (G_TASK (res), error);
}

static void
register_indications_ready (QmiClientImsa *client,
                            GAsyncResult  *res,
                            GTask         *task)
{
    g_autoptr(QmiMessageImsaRegisterIndicationsOutput)  output = NULL;
    GError                                             *error = NULL;

    output = qmi_client_imsa_register_indications_finish (client, res, &error);
    if (!output || !qmi_message_imsa_register_indications_output_get_result (output, &error))
        g_task_return_error (task, error);
    else
        g_task_return_boolean (task, TRUE);
    g_object_unref (task);
}

static void
set_unsolicited_events (MMIfaceModemIms     *self,
                        gboolean             enable,
                        GAsyncReadyCallback  callback,
                        gpointer             user_data)
{
    g_autoptr(QmiMessageImsaRegisterIndicationsInput)  input = NULL;
    Private                                           *priv;
    GTask                                             *task;

    task = g_task_new (self, NULL, callback, user_data);
    priv = get_private (self);
    if (!priv->imsa) {
        g_task_return_boolean (task, TRUE);
        g_object_unref (task);
        return;
    }
    disconnect_reports (priv);
    if (enable) {
        priv->registration_id = g_signal_connect (priv->imsa, "ims-registration-status-changed",
                                                  G_CALLBACK (registration_changed), self);
        priv->services_id = g_signal_connect (priv->imsa, "ims-services-status-changed",
                                              G_CALLBACK (services_changed), self);
    }
    input = qmi_message_imsa_register_indications_input_new ();
    qmi_message_imsa_register_indications_input_set_ims_registration_status_changed (input, enable, NULL);
    qmi_message_imsa_register_indications_input_set_ims_services_status_changed (input, enable, NULL);
    qmi_client_imsa_register_indications (QMI_CLIENT_IMSA (priv->imsa), input, 5, NULL,
                                          (GAsyncReadyCallback) register_indications_ready, task);
}

static void
enable_unsolicited_events (MMIfaceModemIms     *self,
                           GAsyncReadyCallback  callback,
                           gpointer             user_data)
{
    set_unsolicited_events (self, TRUE, callback, user_data);
}

static void
disable_unsolicited_events (MMIfaceModemIms     *self,
                            GAsyncReadyCallback  callback,
                            gpointer             user_data)
{
    set_unsolicited_events (self, FALSE, callback, user_data);
}

/*****************************************************************************/

void
mm_ims_qcom_soc_iface_init (MMIfaceModemImsInterface *iface)
{
    iface->check_support = check_support;
    iface->check_support_finish = check_support_finish;
    iface->set_desired = set_desired;
    iface->set_desired_finish = set_desired_finish;
    iface->enable_unsolicited_events = enable_unsolicited_events;
    iface->enable_unsolicited_events_finish = unsolicited_events_finish;
    iface->disable_unsolicited_events = disable_unsolicited_events;
    iface->disable_unsolicited_events_finish = unsolicited_events_finish;
    iface->load_status = load_status;
    iface->load_status_finish = load_status_finish;
}
