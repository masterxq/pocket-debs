/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The sound card of a phone without the sound: a plugin that takes the place of alsa/libspa-alsa.so (SPA_PLUGIN_DIR).
 *
 * WirePlumber finds one card with the profiles and routes the UCM configuration of the Moto G60s has: two for media, three for calls.
 * Names, priorities and the devices of each were read on the phone. Its nodes are null sinks. What is done to the card is written
 * to the file $CARD_LOG: "profile <name>", "mute <route> <0|1>".
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <spa/monitor/device.h>
#include <spa/monitor/utils.h>
#include <spa/node/node.h>
#include <spa/param/audio/raw.h>
#include <spa/param/param.h>
#include <spa/param/profile.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/filter.h>
#include <spa/pod/parser.h>
#include <spa/support/plugin.h>
#include <spa/utils/keys.h>
#include <spa/utils/names.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>

#define OUT SPA_DIRECTION_OUTPUT
#define IN SPA_DIRECTION_INPUT
#define NONE 0xff

static const struct { const char *name, *type; uint32_t direction, priority; } ports[] = {
	{ "[Out] Bluetooth", "bluetooth", OUT, 100 },
	{ "[In] Bluetooth", "bluetooth", IN, 100 },
	{ "[Out] Speaker", "speaker", OUT, 100 },
	{ "[In] Mic", "mic", IN, 100 },
	{ "[Out] Earpiece", "earpiece", OUT, 300 },
};
static const struct { const char *name; uint32_t port; } devices[] = {
	{ "Voice Call Bluetooth: Bluetooth: sink", 0 },
	{ "Voice Call Bluetooth: Bluetooth: source", 1 },
	{ "Voice Call: Speaker: sink", 2 },
	{ "Voice Call: Mic: source", 3 },
	{ "Voice Call: Earpiece: sink", 4 },
	{ "HiFi: Speaker: sink", 2 },
	{ "HiFi: Mic: source", 3 },
	{ "HiFi: Earpiece: sink", 4 },
};
static const struct { const char *name; uint32_t priority, out, in; } profiles[] = {
	{ "off", 0, NONE, NONE },
	{ "HiFi (Mic, Speaker)", 8200, 5, 6 },
	{ "HiFi (Earpiece, Mic)", 8150, 7, 6 },
	{ "Voice Call (Earpiece, Mic)", 4400, 4, 3 },
	{ "Voice Call (Mic, Speaker)", 4200, 2, 3 },
	{ "Voice Call Bluetooth", 300, 0, 1 },
};

struct card {
	struct spa_handle handle;
	struct spa_device device;
	struct spa_hook_list hooks;
	struct spa_device_info info;
	struct spa_param_info params[4];
	uint32_t profile;
	bool profile_saved, route_saved[SPA_N_ELEMENTS(devices)];
	bool mute[SPA_N_ELEMENTS(ports)];
	float volume[SPA_N_ELEMENTS(ports)][2];
};

static void note(const char *what, const char *name, int value)
{
	FILE *f = fopen(getenv("CARD_LOG") ? getenv("CARD_LOG") : "/dev/null", "a");

	if (f == NULL)
		return;
	if (value < 0)
		fprintf(f, "%s %s\n", what, name);
	else
		fprintf(f, "%s %s %d\n", what, name, value);
	fclose(f);
}

static void emit_node(struct card *c, uint32_t d)
{
	bool out = ports[devices[d].port].direction == OUT;
	char path[64], number[12];
	struct spa_dict_item items[] = {
		SPA_DICT_ITEM_INIT(SPA_KEY_OBJECT_PATH, path),
		SPA_DICT_ITEM_INIT("api.alsa.pcm.card", "0"),
		SPA_DICT_ITEM_INIT("api.alsa.pcm.device", number),
		SPA_DICT_ITEM_INIT("api.alsa.pcm.stream", out ? "playback" : "capture"),
		SPA_DICT_ITEM_INIT("card.profile.device", number),
		SPA_DICT_ITEM_INIT("device.profile.name", devices[d].name),
		SPA_DICT_ITEM_INIT("device.profile.description", ports[devices[d].port].type),
		SPA_DICT_ITEM_INIT("device.routes", "1"),
		SPA_DICT_ITEM_INIT("media.class", out ? "Audio/Sink" : "Audio/Source"),
		SPA_DICT_ITEM_INIT("audio.channels", "2"),
		SPA_DICT_ITEM_INIT("audio.position", "[ FL, FR ]"),
	};
	struct spa_device_object_info info = SPA_DEVICE_OBJECT_INFO_INIT();

	snprintf(path, sizeof(path), "card:%u:%s", d, out ? "playback" : "capture");
	snprintf(number, sizeof(number), "%u", d);
	info.type = SPA_TYPE_INTERFACE_Node;
	info.factory_name = "support.null-audio-sink";
	info.change_mask = SPA_DEVICE_OBJECT_CHANGE_MASK_PROPS;
	info.props = &SPA_DICT_INIT_ARRAY(items);
	spa_device_emit_object_info(&c->hooks, d, &info);
}

static void emit_info(struct card *c, uint32_t changed)
{
	static const struct spa_dict_item items[] = {
		SPA_DICT_ITEM_INIT(SPA_KEY_OBJECT_PATH, "alsa:acp:phone"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_API, "alsa:acp"),
		SPA_DICT_ITEM_INIT(SPA_KEY_MEDIA_CLASS, "Audio/Device"),
		SPA_DICT_ITEM_INIT("alsa.id", "phone"),
		SPA_DICT_ITEM_INIT("alsa.card", "0"),
		SPA_DICT_ITEM_INIT("alsa.card_name", "phone"),
	};
	c->info = SPA_DEVICE_INFO_INIT();
	c->info.change_mask = changed;
	c->info.props = &SPA_DICT_INIT_ARRAY(items);
	c->info.params = c->params;
	c->info.n_params = SPA_N_ELEMENTS(c->params);
	spa_device_emit_info(&c->hooks, &c->info);
}

static void emit_changed(struct card *c, bool profile)
{
	/* the serial tells that there are new values */
	if (profile)
		c->params[1].flags ^= SPA_PARAM_INFO_SERIAL;
	c->params[3].flags ^= SPA_PARAM_INFO_SERIAL;
	emit_info(c, SPA_DEVICE_CHANGE_MASK_PARAMS);
}

static void each_node(struct card *c, bool there)
{
	uint32_t d[] = { profiles[c->profile].out, profiles[c->profile].in };

	SPA_FOR_EACH_ELEMENT_VAR(d, i) {
		if (*i == NONE)
			continue;
		if (there)
			emit_node(c, *i);
		else
			spa_device_emit_object_info(&c->hooks, *i, NULL);
	}
}

static int add_listener(void *object, struct spa_hook *listener, const struct spa_device_events *events, void *data)
{
	struct card *c = object;
	struct spa_hook_list save;

	spa_hook_list_isolate(&c->hooks, &save, listener, events, data);
	emit_info(c, SPA_DEVICE_CHANGE_MASK_PROPS | SPA_DEVICE_CHANGE_MASK_PARAMS);
	each_node(c, true);
	spa_hook_list_join(&c->hooks, &save);
	return 0;
}

static int sync_(void *object, int seq)
{
	struct card *c = object;

	spa_device_emit_result(&c->hooks, seq, 0, 0, NULL);
	return 0;
}

static bool in_profile(uint32_t d, uint32_t profile)
{
	return profiles[profile].out == d || profiles[profile].in == d;
}

static struct spa_pod *build_profile(struct card *c, struct spa_pod_builder *b, uint32_t id, uint32_t i)
{
	struct spa_pod_frame f[2];

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_ParamProfile, id);
	spa_pod_builder_add(b, SPA_PARAM_PROFILE_index, SPA_POD_Int(i),
			    SPA_PARAM_PROFILE_name, SPA_POD_String(profiles[i].name),
			    SPA_PARAM_PROFILE_description, SPA_POD_String(profiles[i].name),
			    SPA_PARAM_PROFILE_priority, SPA_POD_Int(profiles[i].priority),
			    SPA_PARAM_PROFILE_available, SPA_POD_Id(SPA_PARAM_AVAILABILITY_yes), 0);
	spa_pod_builder_prop(b, SPA_PARAM_PROFILE_classes, 0);
	spa_pod_builder_push_struct(b, &f[1]);
	spa_pod_builder_int(b, i ? 2 : 0);
	if (i) {
		spa_pod_builder_add_struct(b, SPA_POD_String("Audio/Source"), SPA_POD_Int(1), SPA_POD_String("card.profile.devices"),
					   SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Int, 1, &profiles[i].in));
		spa_pod_builder_add_struct(b, SPA_POD_String("Audio/Sink"), SPA_POD_Int(1), SPA_POD_String("card.profile.devices"),
					   SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Int, 1, &profiles[i].out));
	}
	spa_pod_builder_pop(b, &f[1]);
	if (id == SPA_PARAM_Profile)
		spa_pod_builder_add(b, SPA_PARAM_PROFILE_save, SPA_POD_Bool(c->profile_saved), 0);
	return spa_pod_builder_pop(b, &f[0]);
}

/* The route of a port; of device d with its volume if d is not NONE */
static struct spa_pod *build_route(struct card *c, struct spa_pod_builder *b, uint32_t id, uint32_t p, uint32_t d)
{
	static const uint32_t map[] = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR };
	static const float soft[] = { 1.0f, 1.0f };
	struct spa_pod_frame f[2];

	spa_pod_builder_push_object(b, &f[0], SPA_TYPE_OBJECT_ParamRoute, id);
	spa_pod_builder_add(b, SPA_PARAM_ROUTE_index, SPA_POD_Int(p),
			    SPA_PARAM_ROUTE_direction, SPA_POD_Id(ports[p].direction),
			    SPA_PARAM_ROUTE_name, SPA_POD_String(ports[p].name),
			    SPA_PARAM_ROUTE_description, SPA_POD_String(ports[p].type),
			    SPA_PARAM_ROUTE_priority, SPA_POD_Int(ports[p].priority),
			    SPA_PARAM_ROUTE_available, SPA_POD_Id(SPA_PARAM_AVAILABILITY_unknown), 0);
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_info, SPA_POD_PROP_FLAG_HINT_DICT);
	spa_pod_builder_add_struct(b, SPA_POD_Int(1), SPA_POD_String("port.type"), SPA_POD_String(ports[p].type));
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_profiles, 0);
	spa_pod_builder_push_array(b, &f[1]);
	for (uint32_t i = 1; i < SPA_N_ELEMENTS(profiles); i++)
		if (devices[profiles[i].out].port == p || devices[profiles[i].in].port == p)
			spa_pod_builder_int(b, i);
	spa_pod_builder_pop(b, &f[1]);
	if (d != NONE) {
		spa_pod_builder_add(b, SPA_PARAM_ROUTE_device, SPA_POD_Int(d), 0);
		spa_pod_builder_prop(b, SPA_PARAM_ROUTE_props, 0);
		spa_pod_builder_add_object(b, SPA_TYPE_OBJECT_Props, id,
			SPA_PROP_mute, SPA_POD_Bool(c->mute[p]),
			SPA_PROP_channelVolumes, SPA_POD_Array(sizeof(float), SPA_TYPE_Float, 2, c->volume[p]),
			SPA_PROP_channelMap, SPA_POD_Array(sizeof(uint32_t), SPA_TYPE_Id, 2, map),
			SPA_PROP_softVolumes, SPA_POD_Array(sizeof(float), SPA_TYPE_Float, 2, soft));
	}
	spa_pod_builder_prop(b, SPA_PARAM_ROUTE_devices, 0);
	spa_pod_builder_push_array(b, &f[1]);
	for (uint32_t i = 0; i < SPA_N_ELEMENTS(devices); i++)
		if (devices[i].port == p)
			spa_pod_builder_int(b, i);
	spa_pod_builder_pop(b, &f[1]);
	if (d != NONE)
		spa_pod_builder_add(b, SPA_PARAM_ROUTE_profile, SPA_POD_Int(c->profile),
				    SPA_PARAM_ROUTE_save, SPA_POD_Bool(c->route_saved[d]), 0);
	return spa_pod_builder_pop(b, &f[0]);
}

static int enum_params(void *object, int seq, uint32_t id, uint32_t start, uint32_t num, const struct spa_pod *filter)
{
	struct card *c = object;
	struct spa_result_device_params result = { .id = id };
	uint8_t buffer[4096];

	for (uint32_t i = start, count = 0; count < num; i++) {
		struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
		struct spa_pod *param;

		if (id == SPA_PARAM_EnumProfile) {
			if (i >= SPA_N_ELEMENTS(profiles))
				break;
			param = build_profile(c, &b, id, i);
		} else if (id == SPA_PARAM_Profile) {
			if (i > 0)
				break;
			param = build_profile(c, &b, id, c->profile);
		} else if (id == SPA_PARAM_EnumRoute) {
			if (i >= SPA_N_ELEMENTS(ports))
				break;
			param = build_route(c, &b, id, i, NONE);
		} else if (id == SPA_PARAM_Route) {
			if (i >= SPA_N_ELEMENTS(devices))
				break;
			if (!in_profile(i, c->profile))
				continue;
			param = build_route(c, &b, id, devices[i].port, i);
		} else {
			return -ENOENT;
		}
		result.index = i;
		result.next = i + 1;
		if (spa_pod_filter(&b, &result.param, param, filter) < 0)
			continue;
		spa_device_emit_result(&c->hooks, seq, 0, SPA_RESULT_TYPE_DEVICE_PARAMS, &result);
		count++;
	}
	return 0;
}

static int set_profile(struct card *c, const struct spa_pod *param)
{
	int index = -1;
	const char *name = NULL;
	bool save = false;

	if (param != NULL && spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamProfile, NULL,
			SPA_PARAM_PROFILE_index, SPA_POD_OPT_Int(&index), SPA_PARAM_PROFILE_name, SPA_POD_OPT_String(&name),
			SPA_PARAM_PROFILE_save, SPA_POD_OPT_Bool(&save)) < 0)
		return -EINVAL;
	for (uint32_t i = 0; index < 0 && name != NULL && i < SPA_N_ELEMENTS(profiles); i++)
		if (spa_streq(name, profiles[i].name))
			index = i;
	if (index < 0 || index >= (int)SPA_N_ELEMENTS(profiles))
		return -EINVAL;
	c->profile_saved = save;
	if ((uint32_t)index != c->profile) {
		each_node(c, false);
		c->profile = index;
		note("profile", profiles[index].name, -1);
		each_node(c, true);
	}
	emit_changed(c, true);
	return 0;
}

static int set_route(struct card *c, const struct spa_pod *param)
{
	int index = -1, d = -1;
	bool save = false, mute;
	struct spa_pod *props = NULL, *volumes = NULL;
	float v[8];

	if (param == NULL || spa_pod_parse_object(param, SPA_TYPE_OBJECT_ParamRoute, NULL,
			SPA_PARAM_ROUTE_index, SPA_POD_OPT_Int(&index), SPA_PARAM_ROUTE_device, SPA_POD_Int(&d),
			SPA_PARAM_ROUTE_props, SPA_POD_OPT_Pod(&props), SPA_PARAM_ROUTE_save, SPA_POD_OPT_Bool(&save)) < 0)
		return -EINVAL;
	if (d < 0 || d >= (int)SPA_N_ELEMENTS(devices) || (index >= 0 && (uint32_t)index != devices[d].port))
		return -EINVAL;
	index = devices[d].port;
	c->route_saved[d] = save;
	if (props != NULL) {
		mute = c->mute[index];
		spa_pod_parse_object(props, SPA_TYPE_OBJECT_Props, NULL, SPA_PROP_mute, SPA_POD_OPT_Bool(&mute),
				     SPA_PROP_channelVolumes, SPA_POD_OPT_Pod(&volumes));
		if (mute != c->mute[index])
			note("mute", ports[index].name, mute);
		c->mute[index] = mute;
		if (volumes != NULL && spa_pod_copy_array(volumes, SPA_TYPE_Float, v, SPA_N_ELEMENTS(v)) >= 2)
			memcpy(c->volume[index], v, sizeof(c->volume[index]));
	}
	emit_changed(c, false);
	return 0;
}

static int set_param(void *object, uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	switch (id) {
	case SPA_PARAM_Profile:
		return set_profile(object, param);
	case SPA_PARAM_Route:
		return set_route(object, param);
	default:
		return -ENOENT;
	}
}

static const struct spa_device_methods card_methods = {
	SPA_VERSION_DEVICE_METHODS,
	.add_listener = add_listener,
	.sync = sync_,
	.enum_params = enum_params,
	.set_param = set_param,
};

/* The monitor: one card, always there */

static int monitor_add_listener(void *object, struct spa_hook *listener, const struct spa_device_events *events, void *data)
{
	static const struct spa_dict_item items[] = {
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_ENUM_API, "udev"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_API, "alsa"),
		SPA_DICT_ITEM_INIT(SPA_KEY_MEDIA_CLASS, "Audio/Device"),
		SPA_DICT_ITEM_INIT("api.alsa.path", "hw:0"),
		SPA_DICT_ITEM_INIT("api.alsa.card", "0"),
		SPA_DICT_ITEM_INIT("api.alsa.card.name", "phone"),
		SPA_DICT_ITEM_INIT("device.bus-path", "platform-sound"),
		SPA_DICT_ITEM_INIT("device.form-factor", "internal"),
		SPA_DICT_ITEM_INIT("device.nick", "phone"),
		SPA_DICT_ITEM_INIT("device.description", "Internal audio"),
	};
	struct card *c = object;
	struct spa_hook_list save;
	struct spa_device_object_info info = SPA_DEVICE_OBJECT_INFO_INIT();
	struct spa_device_info self = SPA_DEVICE_INFO_INIT();

	spa_hook_list_isolate(&c->hooks, &save, listener, events, data);
	spa_device_emit_info(&c->hooks, &self);
	info.type = SPA_TYPE_INTERFACE_Device;
	info.factory_name = SPA_NAME_API_ALSA_ACP_DEVICE;
	info.change_mask = SPA_DEVICE_OBJECT_CHANGE_MASK_FLAGS | SPA_DEVICE_OBJECT_CHANGE_MASK_PROPS;
	info.props = &SPA_DICT_INIT_ARRAY(items);
	spa_device_emit_object_info(&c->hooks, 0, &info);
	spa_hook_list_join(&c->hooks, &save);
	return 0;
}

static const struct spa_device_methods monitor_methods = {
	SPA_VERSION_DEVICE_METHODS,
	.add_listener = monitor_add_listener,
	.sync = sync_,
};

static int get_interface(struct spa_handle *handle, const char *type, void **interface)
{
	if (!spa_streq(type, SPA_TYPE_INTERFACE_Device))
		return -ENOENT;
	*interface = &((struct card *)handle)->device;
	return 0;
}

static int clear(struct spa_handle *handle)
{
	return 0;
}

static size_t get_size(const struct spa_handle_factory *factory, const struct spa_dict *params)
{
	return sizeof(struct card);
}

static int init(const struct spa_handle_factory *factory, struct spa_handle *handle, const struct spa_dict *info,
		const struct spa_support *support, uint32_t n_support)
{
	struct card *c = (struct card *)handle;

	handle->get_interface = get_interface;
	handle->clear = clear;
	spa_hook_list_init(&c->hooks);
	c->device.iface = SPA_INTERFACE_INIT(SPA_TYPE_INTERFACE_Device, SPA_VERSION_DEVICE,
		spa_streq(factory->name, SPA_NAME_API_ALSA_ENUM_UDEV) ? &monitor_methods : &card_methods, c);
	c->params[0] = SPA_PARAM_INFO(SPA_PARAM_EnumProfile, SPA_PARAM_INFO_READ);
	c->params[1] = SPA_PARAM_INFO(SPA_PARAM_Profile, SPA_PARAM_INFO_READWRITE);
	c->params[2] = SPA_PARAM_INFO(SPA_PARAM_EnumRoute, SPA_PARAM_INFO_READ);
	c->params[3] = SPA_PARAM_INFO(SPA_PARAM_Route, SPA_PARAM_INFO_READWRITE);
	for (uint32_t p = 0; p < SPA_N_ELEMENTS(ports); p++)
		c->volume[p][0] = c->volume[p][1] = 1.0f;
	return 0;
}

static const struct spa_interface_info interfaces[] = { { SPA_TYPE_INTERFACE_Device, } };

static int enum_interface_info(const struct spa_handle_factory *factory, const struct spa_interface_info **info, uint32_t *index)
{
	if (*index >= SPA_N_ELEMENTS(interfaces))
		return 0;
	*info = &interfaces[(*index)++];
	return 1;
}

static const struct spa_handle_factory factories[] = {
	{ SPA_VERSION_HANDLE_FACTORY, SPA_NAME_API_ALSA_ENUM_UDEV, NULL, get_size, init, enum_interface_info },
	{ SPA_VERSION_HANDLE_FACTORY, SPA_NAME_API_ALSA_ACP_DEVICE, NULL, get_size, init, enum_interface_info },
};

SPA_EXPORT int spa_handle_factory_enum(const struct spa_handle_factory **factory, uint32_t *index)
{
	if (*index >= SPA_N_ELEMENTS(factories))
		return 0;
	*factory = &factories[(*index)++];
	return 1;
}
