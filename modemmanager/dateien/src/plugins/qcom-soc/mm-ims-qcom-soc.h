/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Voice over LTE with the IMS client in the firmware of Qualcomm modems
 */

#ifndef MM_IMS_QCOM_SOC_H
#define MM_IMS_QCOM_SOC_H

#include "mm-iface-modem-ims.h"
#include "mm-broadband-modem-qmi-qcom-soc.h"

/* The networks this phone model has modem configurations for:
 *
 *   [default]
 *   config=<configuration without voice over LTE>
 *
 *   [<MCC and MNC of the SIM card>]
 *   config=<configuration with voice over LTE>
 *   ims-ip-type=<ipv4, ipv6 or ipv4v6 for the IMS profile; optional, default as in the configuration>
 *   wifi-calling=<wlan or cellular: the access to prefer; without this the network has no Wi-Fi calling>
 */
#define MM_IMS_QCOM_SOC_NETWORKS_FILE "/usr/share/tuxling/qcom-ims-networks.conf"

/* NULL without a file */
gchar    *mm_ims_qcom_soc_dup_networks_file (void);

void      mm_ims_qcom_soc_iface_init        (MMIfaceModemImsInterface    *iface);

/* Whether the phone model offers it and the modem has the settings */
gboolean  mm_ims_qcom_soc_has_wifi_calling  (MMBroadbandModemQmiQcomSoc  *self);

/* Before the modem is enabled: the configuration for the SIM card and its wish */
void      mm_ims_qcom_soc_setup             (MMBroadbandModemQmiQcomSoc  *self,
                                             const gchar                 *imsi,
                                             GAsyncReadyCallback          callback,
                                             gpointer                     user_data);
gboolean  mm_ims_qcom_soc_setup_finish      (MMBroadbandModemQmiQcomSoc  *self,
                                             GAsyncResult                *res,
                                             GError                     **error);

#endif /* MM_IMS_QCOM_SOC_H */
