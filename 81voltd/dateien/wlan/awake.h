/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef WLAN_AWAKE_H
#define WLAN_AWAKE_H

typedef struct awake Awake;

Awake *awake_new(void);
void awake_free(Awake *awake);

/* The phone does not go to sleep for a while from now on */
void awake_hold(Awake *awake);

#endif
