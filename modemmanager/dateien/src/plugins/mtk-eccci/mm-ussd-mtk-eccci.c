/* -*- Mode: C; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*- */
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Codes from the dial pad: which are supplementary services, and the text for the reply of the modem.
 *
 * The text is English with a fixed grammar, one line for each result, so that a user interface can translate it:
 *
 *   <service>: <state>[ (<class>[, <class>...])][ to <number>][ after <n> s]
 *
 *   service  see services[] below
 *   state    enabled | disabled | registered | erased | changed | unknown | not available | no information, and for
 *            "Own number": shown | hidden | always hidden
 *   class    voice | data | fax | SMS | sync data | async data | packet data | PAD
 *
 * Text of the network (USSD) is passed on as it is.
 *
 * Copyright (C) 2026 lisbon port
 */

#include <config.h>

#include <stdlib.h>
#include <string.h>

#include "mm-ussd-mtk-eccci.h"

typedef enum {
    KIND_STATUS,    /* call waiting, barring: <status>,<class> */
    KIND_FORWARD,   /* <status>,<class>,<number>,<type>[,<subaddress>,<type>,<time>] */
    KIND_OWN,       /* presentation of the own number: <setting>,<network> */
    KIND_NUMBER,    /* presentation of numbers: [<setting>,]<network> */
    KIND_PASSWORD,
} Kind;

typedef struct {
    const gchar *code;
    Kind         kind;
    const gchar *tag;   /* of the reply */
    const gchar *name;
} Service;

static const Service services[] = {
    { "43",  KIND_STATUS,   "+CCWA:", "Call waiting" },
    { "21",  KIND_FORWARD,  "+CCFC:", "Call forwarding, all calls" },
    { "67",  KIND_FORWARD,  "+CCFC:", "Call forwarding when busy" },
    { "61",  KIND_FORWARD,  "+CCFC:", "Call forwarding when not answered" },
    { "62",  KIND_FORWARD,  "+CCFC:", "Call forwarding when not reachable" },
    { "002", KIND_FORWARD,  "+CCFC:", "Call forwarding, all kinds" },
    { "004", KIND_FORWARD,  "+CCFC:", "Call forwarding, all conditional kinds" },
    { "33",  KIND_STATUS,   "+CLCK:", "Barring of outgoing calls" },
    { "331", KIND_STATUS,   "+CLCK:", "Barring of outgoing international calls" },
    { "332", KIND_STATUS,   "+CLCK:", "Barring of outgoing international calls except home" },
    { "35",  KIND_STATUS,   "+CLCK:", "Barring of incoming calls" },
    { "351", KIND_STATUS,   "+CLCK:", "Barring of incoming calls when roaming" },
    { "330", KIND_STATUS,   "+CLCK:", "Barring of all calls" },
    { "333", KIND_STATUS,   "+CLCK:", "Barring of all outgoing calls" },
    { "353", KIND_STATUS,   "+CLCK:", "Barring of all incoming calls" },
    { "31",  KIND_OWN,      "+CLIR:", "Own number" },
    { "30",  KIND_NUMBER,   "+CLIP:", "Number of the caller" },
    { "76",  KIND_NUMBER,   "+COLP:", "Number of the called party" },
    { "77",  KIND_NUMBER,   "+COLR:", "Own number when called" },
    { "03",  KIND_PASSWORD, "+CPWD:", "Barring password" },
};

static const gchar *class_names[] = {
    "voice", "data", "fax", "SMS", "sync data", "async data", "packet data", "PAD"
};

struct _MMMtkServiceCode {
    const Service *service;
    gchar         *dialled;
    gchar         *action;  /* "*", "#", "*#", "**", "##" */
};

void
mm_mtk_service_code_free (MMMtkServiceCode *code)
{
    g_free (code->dialled);
    g_free (code->action);
    g_free (code);
}

MMMtkCodeKind
mm_mtk_code_parse (const gchar       *dialled,
                   MMMtkServiceCode **service)
{
    /* only codes the phone itself deals with: the PIN must not go to the network */
    static const gchar    *local[] = { "04", "042", "05", "052", "06" };
    g_autoptr(GRegex)      regex = NULL;
    g_autoptr(GMatchInfo)  info = NULL;
    g_autofree gchar      *sc = NULL;
    guint                  i;

    *service = NULL;
    regex = g_regex_new ("^(\\*\\*|\\*#|##|\\*|#)(\\d{2,3})((?:\\*[0-9+]*)*)#$", G_REGEX_DOLLAR_ENDONLY, 0, NULL);
    if (!g_regex_match (regex, dialled, 0, &info))
        return MM_MTK_CODE_USSD;
    sc = g_match_info_fetch (info, 2);
    for (i = 0; i < G_N_ELEMENTS (local); i++)
        if (g_str_equal (sc, local[i]))
            return MM_MTK_CODE_LOCAL;
    for (i = 0; i < G_N_ELEMENTS (services); i++) {
        if (!g_str_equal (sc, services[i].code))
            continue;
        *service = g_new0 (MMMtkServiceCode, 1);
        (*service)->service = &services[i];
        (*service)->dialled = g_strdup (dialled);
        (*service)->action = g_match_info_fetch (info, 1);
        return MM_MTK_CODE_SERVICE;
    }
    return MM_MTK_CODE_USSD;
}

gchar *
mm_mtk_service_code_command (const MMMtkServiceCode *code)
{
    /* Showing or hiding the own number for all calls is a setting of the modem, not of the network */
    if (code->service->kind == KIND_OWN && !g_str_equal (code->action, "*#"))
        return g_strdup (code->action[0] == '*' ? "+CLIR=1" : "+CLIR=2");
    return g_strdup_printf ("+ECUSD=1,1,\"%s\"", code->dialled);
}

const gchar *
mm_mtk_service_code_name (const MMMtkServiceCode *code)
{
    return code->service->name;
}

/* the state after a change that was accepted */
static const gchar *
action_state (const MMMtkServiceCode *code)
{
    if (code->service->kind == KIND_PASSWORD)
        return "changed";
    if (code->service->kind == KIND_OWN)
        return code->action[0] == '*' ? "hidden" : "shown";
    if (g_str_equal (code->action, "**"))
        return code->service->kind == KIND_FORWARD ? "registered" : "enabled";
    if (g_str_equal (code->action, "##"))
        return code->service->kind == KIND_FORWARD ? "erased" : "disabled";
    return code->action[0] == '*' ? "enabled" : "disabled";
}

static gboolean
field_number (gchar **fields,
              guint   i,
              guint  *value)
{
    if (i >= g_strv_length (fields) || !g_ascii_isdigit (fields[i][0]))
        return FALSE;
    *value = (guint) strtoul (fields[i], NULL, 10);
    return TRUE;
}

static const gchar *
own_number_state (guint setting,
                  guint network)
{
    /* 3GPP TS 27.007, 7.7: <n> is the setting of the modem (1: hide, 2: show), <m> the state in the network */
    switch (network) {
    case 0:  return setting == 1 ? "hidden" : setting == 2 ? "shown" : "not available";
    case 1:  return "always hidden";
    case 3:  return setting == 2 ? "shown" : "hidden";
    case 4:  return setting == 1 ? "hidden" : "shown";
    default: return "unknown";
    }
}

static void
append_classes (GString *text,
                guint    classes)
{
    const gchar *sep = " (";
    guint        i;

    for (i = 0; i < G_N_ELEMENTS (class_names); i++) {
        if (!(classes & (1u << i)))
            continue;
        g_string_append_printf (text, "%s%s", sep, class_names[i]);
        sep = ", ";
    }
    if (*sep == ',')
        g_string_append_c (text, ')');
}

/* results that differ only in the class are one line of text */
typedef struct {
    gboolean  enabled;
    guint     classes;
    guint     time;
    gchar    *number;
} Result;

static void
result_free (Result *r)
{
    g_free (r->number);
    g_free (r);
}

static void
add_result (GPtrArray  *results,
            Kind        kind,
            gchar     **fields)
{
    g_autofree gchar *number = NULL;
    guint             status = 0, class = 0, type = 0, seconds = 0;
    Result           *r;
    guint             i;

    if (!field_number (fields, 0, &status))
        return;
    field_number (fields, 1, &class);
    if (kind == KIND_FORWARD && g_strv_length (fields) > 2) {
        field_number (fields, 3, &type);
        field_number (fields, 6, &seconds);
        if (fields[2][0])
            number = g_strdup_printf ("%s%s", type == 145 && fields[2][0] != '+' ? "+" : "", fields[2]);
    }
    for (i = 0; i < results->len; i++) {
        r = g_ptr_array_index (results, i);
        if (r->enabled == !!status && r->time == seconds && !g_strcmp0 (r->number, number)) {
            r->classes |= class;
            return;
        }
    }
    r = g_new0 (Result, 1);
    r->enabled = !!status;
    r->classes = class;
    r->time = seconds;
    r->number = g_steal_pointer (&number);
    g_ptr_array_add (results, r);
}

static gchar *
results_text (const MMMtkServiceCode *code,
              GPtrArray              *results)
{
    GString *text = g_string_new (NULL);
    guint    i;

    for (i = 0; i < results->len; i++) {
        Result *r = g_ptr_array_index (results, i);

        if (!r->enabled)
            continue;
        g_string_append_printf (text, "%s%s: enabled", text->len ? "\n" : "", code->service->name);
        append_classes (text, r->classes);
        if (r->number)
            g_string_append_printf (text, " to %s", r->number);
        if (r->time)
            g_string_append_printf (text, " after %u s", r->time);
    }
    /* the classes that are off are only worth a line when nothing is on */
    if (!text->len)
        g_string_append_printf (text, "%s: disabled", code->service->name);
    return g_string_free (text, FALSE);
}

gchar *
mm_mtk_service_code_text (const MMMtkServiceCode *code,
                          const gchar            *reply)
{
    const Service         *service = code->service;
    gboolean               query = g_str_equal (code->action, "*#");
    g_autoptr(GPtrArray)   results = g_ptr_array_new_with_free_func ((GDestroyNotify) result_free);
    g_auto(GStrv)          lines = g_strsplit_set (reply ? reply : "", "\r\n", -1);
    const gchar           *state = NULL;
    guint                  i, j;

    for (i = 0; lines[i]; i++) {
        g_auto(GStrv) fields = NULL;
        guint         a = 0, b = 0;

        if (!g_str_has_prefix (lines[i], service->tag))
            continue;
        fields = g_strsplit (lines[i] + strlen (service->tag), ",", -1);
        for (j = 0; fields[j]; j++) {
            g_strdelimit (fields[j], "\"", ' ');
            g_strstrip (fields[j]);
        }
        switch (service->kind) {
        case KIND_STATUS:
        case KIND_FORWARD:
            add_result (results, service->kind, fields);
            break;
        case KIND_OWN:
            if (field_number (fields, 0, &a) && field_number (fields, 1, &b))
                state = own_number_state (a, b);
            break;
        case KIND_NUMBER:
            /* +COLR has only the state in the network */
            if (field_number (fields, 1, &b) || field_number (fields, 0, &b))
                state = b == 0 ? "not available" : b == 1 ? "enabled" : "unknown";
            break;
        case KIND_PASSWORD:
        default:
            break;
        }
    }

    if (!query) {
        /* The network may answer a change with the new state: only that counts when it is not what was asked for */
        gboolean on = code->action[0] == '*';

        for (i = 0; i < results->len; i++)
            if (((Result *) g_ptr_array_index (results, i))->enabled == on)
                break;
        if (results->len && i == results->len)
            return results_text (code, results);
        return g_strdup_printf ("%s: %s", service->name, action_state (code));
    }
    if (results->len)
        return results_text (code, results);
    return g_strdup_printf ("%s: %s", service->name, state ? state : "no information");
}

/*****************************************************************************/

/* The modem gives text in the GSM 7 bit alphabet as one byte for each character (AT+CSCS="IRA"): ISO 8859-1, the euro
 * sign as 0x80 and the Greek letters at their place in the GSM alphabet. Line breaks and quotation marks are not
 * escaped. Text in UCS-2 and data (8 bit) always come in hexadecimal digits. */
static gchar *
decode_bytes (const gchar *str)
{
    static const gunichar  greek[] = { 0x394, 0, 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e };
    GString               *text = g_string_new (NULL);
    const guchar          *p;

    for (p = (const guchar *) str; *p; p++) {
        if (*p == 0x80)
            g_string_append_unichar (text, 0x20ac);
        else if (*p >= 0x10 && *p < 0x10 + G_N_ELEMENTS (greek) && greek[*p - 0x10])
            g_string_append_unichar (text, greek[*p - 0x10]);
        else if (*p == '\r') {
            /* also used as padding at the end */
            if (p[1] && p[1] != '\n')
                g_string_append_c (text, '\n');
        } else if (*p == '\n' || *p == '\t' || (*p >= 0x20 && *p != 0x7f && !(*p > 0x80 && *p < 0xa0)))
            g_string_append_unichar (text, *p);
    }
    return g_string_free (text, FALSE);
}

static gchar *
decode_hex (const gchar *str,
            gboolean     ucs2)
{
    gsize                 len = strlen (str), i;
    g_autoptr(GByteArray) bytes = g_byte_array_new ();
    g_autofree gchar     *text = NULL;

    if (!len || len % (ucs2 ? 4 : 2))
        return NULL;
    for (i = 0; i < len; i += 2) {
        guint8 byte;

        if (!g_ascii_isxdigit (str[i]) || !g_ascii_isxdigit (str[i + 1]))
            return NULL;
        byte = (guint8) (g_ascii_xdigit_value (str[i]) << 4 | g_ascii_xdigit_value (str[i + 1]));
        g_byte_array_append (bytes, &byte, 1);
    }
    if (ucs2)
        text = g_convert ((const gchar *) bytes->data, bytes->len, "UTF-8", "UTF-16BE", NULL, NULL, NULL);
    else
        text = g_convert ((const gchar *) bytes->data, bytes->len, "UTF-8", "ISO-8859-1", NULL, NULL, NULL);
    /* a zero in the text ends it */
    return text ? g_strdup (text) : NULL;
}

/* Alphabet of the data coding scheme, 3GPP TS 23.038, section 5 */
static void
dcs_alphabet (guint     dcs,
              gboolean *ucs2,
              gboolean *data)
{
    guint group = (dcs >> 4) & 0xf;

    *ucs2 = *data = FALSE;
    if (dcs == 0x11)
        *ucs2 = TRUE;       /* UCS-2, preceded by the language */
    else if ((group >= 4 && group <= 7) || group == 9) {
        *ucs2 = (dcs & 0xc) == 0x8;
        *data = (dcs & 0xc) == 0x4;
    } else if (group == 15)
        *data = (dcs & 0x4) != 0;
}

gchar *
mm_mtk_ussd_decode (const gchar *str,
                    guint        dcs)
{
    gboolean  ucs2, data;
    gchar    *text = NULL;

    dcs_alphabet (dcs, &ucs2, &data);
    /* the language in front of the text: two characters, with 0x10 followed by CR */
    if (dcs == 0x11 && strlen (str) > 4)
        str += 4;
    else if (dcs == 0x10 && strlen (str) > 3 && str[2] == '\r')
        str += 3;
    if (ucs2 || data)
        text = decode_hex (str, ucs2);
    if (text)
        return text;
    /* not as expected: better as it is than nothing */
    return decode_bytes (str);
}

gchar *
mm_mtk_ussd_quote (const gchar *str)
{
    GString *quoted;

    /* 182 characters fit into a USSD message */
    if (!str[0] || strlen (str) > 182)
        return NULL;
    quoted = g_string_new (NULL);
    for (; *str; str++) {
        if (*str < 0x20 || *str > 0x7e) {
            g_string_free (quoted, TRUE);
            return NULL;
        }
        if (*str == '"' || *str == '\\')
            g_string_append_printf (quoted, "\\%02X", (guint) *str);
        else
            g_string_append_c (quoted, *str);
    }
    return g_string_free (quoted, FALSE);
}
