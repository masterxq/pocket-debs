/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 lisbon port */

#ifndef MM_USSD_MTK_ECCCI_H
#define MM_USSD_MTK_ECCCI_H

#include <glib.h>

/* What a string from the dial pad is (3GPP TS 22.030) */
typedef enum {
    MM_MTK_CODE_USSD,       /* anything else: to the network as USSD */
    MM_MTK_CODE_SERVICE,    /* supplementary service: call waiting, forwarding, ... */
    MM_MTK_CODE_LOCAL,      /* PIN, PUK, IMEI: a matter of the phone, never sent to the network */
} MMMtkCodeKind;

typedef struct _MMMtkServiceCode MMMtkServiceCode;

MMMtkCodeKind     mm_mtk_code_parse           (const gchar             *dialled,
                                               MMMtkServiceCode       **service);
void              mm_mtk_service_code_free    (MMMtkServiceCode        *code);
/* AT command for the code */
gchar            *mm_mtk_service_code_command (const MMMtkServiceCode  *code);
/* name of the service, as in the text of the reply */
const gchar      *mm_mtk_service_code_name    (const MMMtkServiceCode  *code);
/* text for the reply of the modem (lines before OK) */
gchar            *mm_mtk_service_code_text    (const MMMtkServiceCode  *code,
                                               const gchar             *reply);

/* the string of +CUSD as UTF-8 */
gchar            *mm_mtk_ussd_decode          (const gchar             *str,
                                               guint                    dcs);
/* a string for AT+ECUSD=2,1, NULL if it cannot be sent */
gchar            *mm_mtk_ussd_quote           (const gchar             *str);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMMtkServiceCode, mm_mtk_service_code_free)

#endif /* MM_USSD_MTK_ECCCI_H */
