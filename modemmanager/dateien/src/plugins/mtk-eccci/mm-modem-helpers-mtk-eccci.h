/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Replies and reports of the MediaTek modem of the MT6785 (no ports, no
 * modem object), see tests/test-modem-helpers-mtk-eccci.c.
 */

#ifndef MM_MODEM_HELPERS_MTK_ECCCI_H
#define MM_MODEM_HELPERS_MTK_ECCCI_H

#include <glib.h>

/* One address field as the modem reports it: IPv4 "a.b.c.d", IPv4 with mask
 * "a.b.c.d.m.m.m.m", IPv6 in colon form, IPv6 as 16 hex bytes with colons, or
 * IPv6 (with mask) as 16 (32) dotted decimal bytes. FALSE: unspecified or not
 * an address. */
gboolean mm_mtk_eccci_parse_address (const gchar  *field,
                                     gchar       **out_v4,
                                     guint        *out_v4_prefix,
                                     gchar       **out_v6);

/* Fields of an information response line after its tag, trimmed and unquoted */
GStrv mm_mtk_eccci_split_fields (const gchar *line,
                                 const gchar *tag);

/* The lines of a +CGCONTRDP reply for one PDN:
 *   +CGCONTRDP: <cid>,<bearer_id>,<apn>,<addr[.mask]>,<gw>,<dns1>,<dns2>,<pcscf1>,<pcscf2>,<signalling>
 * with one or more lines per address family; everything after the APN may be
 * empty or missing. More than two servers come in further lines. */
typedef struct {
    guint      lines;       /* lines for this PDN, 0: none */
    gchar     *apn;         /* of the first line with one, NULL: none */
    gboolean   apn_differs; /* lines with different APNs */
    gchar     *ipv4;
    guint      ipv4_prefix; /* 0: not reported */
    gchar     *ipv4_gateway;
    gchar     *ipv6;
    GPtrArray *dns4;
    GPtrArray *dns6;
    GPtrArray *pcscf4;      /* P-CSCF in the order reported, without repetitions */
    GPtrArray *pcscf6;
    gint       signalling;  /* IM CN subsystem signalling flag, -1: not reported */
    guint      ebi;         /* EPS bearer identity, 5 to 15, 0: not reported */
} MMMtkEccciPdnDetails;

MMMtkEccciPdnDetails *mm_mtk_eccci_pdn_details_new  (const gchar          *response,
                                                     guint                 cid);
void                  mm_mtk_eccci_pdn_details_free (MMMtkEccciPdnDetails *details);

G_DEFINE_AUTOPTR_CLEANUP_FUNC (MMMtkEccciPdnDetails, mm_mtk_eccci_pdn_details_free)

/* Operators the modem registers at for IMS besides the few it knows: the value of its setting
 *   AT+ECFGSET="mncmcc_whitelist","<number of digits of n><n>{<length><MNC><length><MCC>}"
 * for one operator, MCC and MNC as in the operator identifier of the SIM card (5 or 6 digits). NULL: it is none. */
gchar *mm_mtk_eccci_ims_operators (const gchar *operator_identifier);

/* Whether the setting has this value already, from the reply to AT+ECFGGET="mncmcc_whitelist" */
gboolean mm_mtk_eccci_ims_operators_are_set (const gchar *response,
                                             const gchar *operators);

/* A dedicated bearer of the PDN p_cid from a +CGSCONTRDP reply:
 *   +CGSCONTRDP: <cid>,<p_cid>,<bearer_id>[,<signalling>]
 * cid: which one, 0: the first. FALSE: none. */
gboolean mm_mtk_eccci_parse_dedicated_bearer (const gchar *response,
                                              guint        p_cid,
                                              guint       *cid,
                                              guint       *ebi);

/* The APN of a PDN as reported: the requested one, alone or with the complete operator suffix */
gboolean mm_mtk_eccci_apn_matches (const gchar *apn,
                                   const gchar *reported);

/* Addresses of "+EIF: <id>, ifup, <type>[, <ipv4>][, <ipv6>], <cause>", from the fields after <type> */
void mm_mtk_eccci_parse_eif_addresses (const gchar  *fields,
                                       gchar       **out_v4,
                                       gchar       **out_v6);

/* Whether an interface report and a PDN are the same one, by the addresses
 * the network assigned (NULL: not known). For IPv6 the interface identifier
 * counts, and the prefix when both sides have a global one: the reports have
 * the link-local address. */
typedef enum {
    MM_MTK_ECCCI_ADDRESSES_DIFFERENT,
    MM_MTK_ECCCI_ADDRESSES_SAME,
    MM_MTK_ECCCI_ADDRESSES_UNKNOWN /* nothing to compare */
} MMMtkEccciAddresses;

MMMtkEccciAddresses mm_mtk_eccci_compare_addresses (const gchar *a_v4,
                                                    const gchar *a_v6,
                                                    const gchar *b_v4,
                                                    const gchar *b_v6);

/* IMS registration, reply to AT+CIREG?: "+CIREG: <reports>,<registered>[,<features>]" */
typedef enum {
    MM_MTK_ECCCI_IMS_UNKNOWN,
    MM_MTK_ECCCI_IMS_NO,
    MM_MTK_ECCCI_IMS_YES
} MMMtkEccciIms;

gboolean mm_mtk_eccci_parse_cireg_response (const gchar    *response,
                                            MMMtkEccciIms  *registered,
                                            MMMtkEccciIms  *voice,
                                            GError        **error);

/* What the SIM card made of a challenge of the network (AKA, 3GPP TS 31.102
 * and TS 33.102). The values are hex digits and secret: never in the log, and
 * cleared after use. */
typedef enum {
    MM_MTK_ECCCI_AKA_ERROR,
    MM_MTK_ECCCI_AKA_OK,      /* res, ck, ik */
    MM_MTK_ECCCI_AKA_SYNC,    /* auts */
    MM_MTK_ECCCI_AKA_MAC,     /* not a challenge for this card */
    MM_MTK_ECCCI_AKA_REFUSED, /* any other status word */
    MM_MTK_ECCCI_AKA_NO_APP,
    MM_MTK_ECCCI_AKA_LOCKED,
    MM_MTK_ECCCI_AKA_BUSY,
    MM_MTK_ECCCI_AKA_TIMEOUT
} MMMtkEccciAkaResult;

typedef struct {
    MMMtkEccciAkaResult result;
    gchar               res[2 * 16 + 1];
    gchar               ck[2 * 16 + 1];
    gchar               ik[2 * 16 + 1];
    gchar               auts[2 * 14 + 1];
} MMMtkEccciAka;

/* Reply to AT+CGLA with AUTHENTICATE: "+CGLA: <digits>,\"<data><sw1><sw2>\"".
 * more: that many bytes of the answer have still to be fetched from the card,
 * 0: this is all. */
void mm_mtk_eccci_parse_cgla_response (const gchar   *response,
                                       MMMtkEccciAka *aka,
                                       guint         *more);

/* Exactly len hex digits */
gboolean mm_mtk_eccci_is_hex (const gchar *str,
                              gsize        len);

#endif /* MM_MODEM_HELPERS_MTK_ECCCI_H */
