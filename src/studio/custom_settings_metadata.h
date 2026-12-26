/*
 * Copyright (c) 2026 cormoran
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cormoran/zmk/custom_settings.h>
#include <cormoran/zmk/custom_settings/custom_settings.pb.h>

/* Owned by the sender through the last encode pass. Snapshot the immutable
 * list instead of retaining an evictable array element view. */
struct constraint_list {
    const struct zmk_custom_setting_constraint *items;
    size_t count;
};

int custom_settings_scalar_to_proto(const struct zmk_custom_setting_value *src,
                                    cormoran_zmk_custom_settings_SettingScalarValue *dest);

void custom_settings_prepare_meta(const struct zmk_custom_setting *setting,
                                  struct constraint_list *list,
                                  cormoran_zmk_custom_settings_SettingMeta *dest);
