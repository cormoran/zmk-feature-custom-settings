/*
 * Copyright (c) 2026 cormoran
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>
#include <pb_encode.h>
#include "custom_settings_metadata.h"
#include "../custom_settings_internal.h"

/* Match the original nanopb max_count and max_size (including NUL). */
#define MAX_CONSTRAINTS 8
#define MAX_OPTIONS 8
#define MAX_LABEL_BYTES 31

static cormoran_zmk_custom_settings_SettingConfidentiality
proto_confidentiality(enum zmk_custom_setting_confidentiality confidentiality) {
    return (cormoran_zmk_custom_settings_SettingConfidentiality)confidentiality;
}

static cormoran_zmk_custom_settings_SettingPermission
proto_permission(enum zmk_custom_setting_permission permission) {
    return (cormoran_zmk_custom_settings_SettingPermission)permission;
}

int custom_settings_scalar_to_proto(const struct zmk_custom_setting_value *src,
                                    cormoran_zmk_custom_settings_SettingScalarValue *dest) {
    *dest = (cormoran_zmk_custom_settings_SettingScalarValue)
        cormoran_zmk_custom_settings_SettingScalarValue_init_zero;

    switch (src->type) {
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BYTES:
        dest->which_value_type = cormoran_zmk_custom_settings_SettingScalarValue_bytes_value_tag;
        if (src->size > sizeof(src->bytes_value) ||
            src->size > sizeof(dest->value_type.bytes_value.bytes)) {
            return -EMSGSIZE;
        }
        dest->value_type.bytes_value.size = src->size;
        memcpy(dest->value_type.bytes_value.bytes, src->bytes_value, src->size);
        return 0;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32:
        dest->which_value_type = cormoran_zmk_custom_settings_SettingScalarValue_int32_value_tag;
        dest->value_type.int32_value = src->int32_value;
        return 0;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BOOL:
        dest->which_value_type = cormoran_zmk_custom_settings_SettingScalarValue_bool_value_tag;
        dest->value_type.bool_value = src->bool_value;
        return 0;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING:
        dest->which_value_type = cormoran_zmk_custom_settings_SettingScalarValue_string_value_tag;
        memcpy(dest->value_type.string_value, src->string_value,
               MIN(sizeof(dest->value_type.string_value) - 1, sizeof(src->string_value)));
        return 0;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BEHAVIOR:
        dest->which_value_type = cormoran_zmk_custom_settings_SettingScalarValue_behavior_value_tag;
        dest->value_type.behavior_value.behavior_id = src->behavior_value.behavior_id;
        dest->value_type.behavior_value.param1 = src->behavior_value.param1;
        dest->value_type.behavior_value.param2 = src->behavior_value.param2;
        return 0;
    default:
        return -EINVAL;
    }
}

static bool encode_values(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    const struct zmk_custom_setting_options *options = *arg;
    for (size_t i = 0; i < MIN(options->count, MAX_OPTIONS); i++) {
        cormoran_zmk_custom_settings_SettingScalarValue value;
        if (custom_settings_scalar_to_proto(&options->values[i], &value) < 0 ||
            !pb_encode_tag_for_field(stream, field) ||
            !pb_encode_submessage(stream, cormoran_zmk_custom_settings_SettingScalarValue_fields,
                                  &value)) {
            return false;
        }
    }
    return true;
}

static bool encode_labels(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    const struct zmk_custom_setting_options *options = *arg;
    for (size_t i = 0; i < MIN(options->count, MAX_OPTIONS); i++) {
        const char *label = options->labels ? options->labels[i] : NULL;
        label = label ? label : "";
        if (!pb_encode_tag_for_field(stream, field) ||
            !pb_encode_string(stream, (const pb_byte_t *)label,
                              bounded_strlen(label, MAX_LABEL_BYTES))) {
            return false;
        }
    }
    return true;
}

static int constraint_to_proto(const struct zmk_custom_setting_constraint *src,
                               cormoran_zmk_custom_settings_SettingConstraint *dest) {
    *dest = (cormoran_zmk_custom_settings_SettingConstraint)
        cormoran_zmk_custom_settings_SettingConstraint_init_zero;

    switch (src->type) {
    case ZMK_CUSTOM_SETTING_CONSTRAINT_NONE:
        return -ENOENT;
    case ZMK_CUSTOM_SETTING_CONSTRAINT_RANGE: {
        dest->which_constraint_type = cormoran_zmk_custom_settings_SettingConstraint_range_tag;
        dest->constraint_type.range.has_min = true;
        dest->constraint_type.range.has_max = true;
        int ret =
            custom_settings_scalar_to_proto(&src->range.min, &dest->constraint_type.range.min);
        if (ret < 0) {
            return ret;
        }
        return custom_settings_scalar_to_proto(&src->range.max, &dest->constraint_type.range.max);
    }
    case ZMK_CUSTOM_SETTING_CONSTRAINT_OPTIONS:
        /* The legacy encoder skipped an entire invalid constraint. Once its
         * tag is written, failing a callback would abort the whole response. */
        if (src->options.count && !src->options.values) {
            return -EINVAL;
        }
        for (size_t i = 0; i < MIN(src->options.count, MAX_OPTIONS); i++) {
            cormoran_zmk_custom_settings_SettingScalarValue value;
            int ret = custom_settings_scalar_to_proto(&src->options.values[i], &value);
            if (ret < 0) {
                return ret;
            }
        }
        dest->which_constraint_type = cormoran_zmk_custom_settings_SettingConstraint_options_tag;
        dest->constraint_type.options.values =
            (pb_callback_t){.funcs.encode = encode_values, .arg = (void *)&src->options};
        dest->constraint_type.options.labels =
            (pb_callback_t){.funcs.encode = encode_labels, .arg = (void *)&src->options};
        return 0;
    case ZMK_CUSTOM_SETTING_CONSTRAINT_HID_USAGE:
        dest->which_constraint_type = cormoran_zmk_custom_settings_SettingConstraint_hid_usage_tag;
        dest->constraint_type.hid_usage.usage_page = src->hid_usage.usage_page;
        dest->constraint_type.hid_usage.usage_min = src->hid_usage.usage_min;
        dest->constraint_type.hid_usage.usage_max = src->hid_usage.usage_max;
        return 0;
    case ZMK_CUSTOM_SETTING_CONSTRAINT_LAYER_ID:
        dest->which_constraint_type = cormoran_zmk_custom_settings_SettingConstraint_layer_id_tag;
        return 0;
    case ZMK_CUSTOM_SETTING_CONSTRAINT_BEHAVIOR_ID:
        dest->which_constraint_type =
            cormoran_zmk_custom_settings_SettingConstraint_behavior_id_tag;
        return 0;
    default:
        return -EINVAL;
    }
}

static bool encode_constraints(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    const struct constraint_list *list = *arg;
    size_t sent = 0;
    for (size_t i = 0; i < list->count && sent < MAX_CONSTRAINTS; i++) {
        cormoran_zmk_custom_settings_SettingConstraint constraint;
        if (constraint_to_proto(&list->items[i], &constraint) < 0) {
            continue;
        }
        if (!pb_encode_tag_for_field(stream, field) ||
            !pb_encode_submessage(stream, cormoran_zmk_custom_settings_SettingConstraint_fields,
                                  &constraint)) {
            return false;
        }
        sent++;
    }
    return true;
}

void custom_settings_prepare_meta(const struct zmk_custom_setting *setting,
                                  struct constraint_list *list,
                                  cormoran_zmk_custom_settings_SettingMeta *dest) {
    *dest = (cormoran_zmk_custom_settings_SettingMeta)
        cormoran_zmk_custom_settings_SettingMeta_init_zero;

    dest->confidentiality = proto_confidentiality(setting->confidentiality);
    dest->read_permission = proto_permission(setting->read_permission);
    dest->write_permission = proto_permission(setting->write_permission);

    /* A keyspace slot's own constraints are always empty (they describe its
     * opaque blob, which has none of its own) - present the owning
     * keyspace's PAYLOAD constraints instead, matching what
     * zmk_custom_setting_write validates a write against. */
    const struct zmk_custom_setting_keyspace *keyspace = zmk_custom_setting_keyspace_of(setting);
    list->items = keyspace ? keyspace->constraints : setting->constraints;
    list->count = keyspace ? keyspace->constraints_count : setting->constraints_count;
    dest->constraints = (pb_callback_t){.funcs.encode = encode_constraints, .arg = list};
}
