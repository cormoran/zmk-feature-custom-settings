/*
 * Copyright (c) 2026 cormoran
 *
 * SPDX-License-Identifier: MIT
 */

/*
 * Array settings (CONFIG_ZMK_CUSTOM_SETTINGS_ARRAY).
 *
 * A registered ZMK_CUSTOM_SETTING_ARRAY_DEFINE array has exactly one
 * compile-time struct zmk_custom_setting descriptor (array_index ==
 * ZMK_CUSTOM_SETTING_ARRAY_NONE); its elements are not individually
 * registered. Instead, zmk_custom_setting_find_array_element hands out a
 * short-lived "index view" - a struct zmk_custom_setting pulled from the
 * array_view_pool below and pointed at the array's shared array_state - so
 * callers still get an ordinary `const struct zmk_custom_setting *` for one
 * element without an O(max array length) registration cost. Every element's
 * value/dirty/has_persistent bit lives in the array's own array_state
 * buffers (see struct zmk_custom_setting_array_state in the public header),
 * not in a per-element struct zmk_custom_setting_state.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

#include <cormoran/zmk/custom_settings.h>

#include "custom_settings_internal.h"

/* Slots are byte-addressed. memcpy permits unaligned storage and keeps the
 * public carrier and the packed flash format independent of the RAM layout. */
static uint8_t *array_slot(const struct zmk_custom_setting *array, uint32_t index) {
    return array->array_state->values +
           index * ZMK_CUSTOM_SETTING_ARRAY_SLOT_SIZE(array->value_type);
}

void array_store_locked(const struct zmk_custom_setting *array, uint32_t index,
                        const struct zmk_custom_setting_value *value) {
    uint8_t *slot = array_slot(array, index);
    switch (array->value_type) {
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BOOL:
        memcpy(slot, &value->bool_value, sizeof(value->bool_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32:
        memcpy(slot, &value->int32_value, sizeof(value->int32_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BEHAVIOR:
        memcpy(slot, &value->behavior_value, sizeof(value->behavior_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING:
        memcpy(slot, value->string_value, CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE);
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BYTES: {
        zmk_custom_setting_array_length_t len = MIN(value->size, sizeof(value->bytes_value));
        memcpy(slot, &len, sizeof(len));
        memcpy(slot + sizeof(len), value->bytes_value, len);
        break;
    }
    default:
        __ASSERT_NO_MSG(false);
    }
}

void array_load_locked(const struct zmk_custom_setting *view,
                       struct zmk_custom_setting_value *value) {
    const uint8_t *slot = array_slot(view, view->array_index);
    *value = (struct zmk_custom_setting_value){.type = view->value_type};
    switch (view->value_type) {
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BOOL:
        memcpy(&value->bool_value, slot, sizeof(value->bool_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32:
        memcpy(&value->int32_value, slot, sizeof(value->int32_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BEHAVIOR:
        memcpy(&value->behavior_value, slot, sizeof(value->behavior_value));
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING:
        memcpy(value->string_value, slot, CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE);
        normalize_string(value);
        break;
    case ZMK_CUSTOM_SETTING_VALUE_TYPE_BYTES: {
        zmk_custom_setting_array_length_t len;
        memcpy(&len, slot, sizeof(len));
        value->size = len;
        memcpy(value->bytes_value, slot + sizeof(len), len);
        break;
    }
    default:
        __ASSERT_NO_MSG(false);
    }
}

static void move_slots(const struct zmk_custom_setting *array, uint32_t to, uint32_t from,
                       uint32_t count) {
    struct zmk_custom_setting_array_state *state = array->array_state;
    memmove(array_slot(array, to), array_slot(array, from),
            count * ZMK_CUSTOM_SETTING_ARRAY_SLOT_SIZE(array->value_type));
    /* Flash records belong to indices. Only the in-memory values move. */
    for (uint32_t i = to; i < to + count; i++) {
        state->dirty[i] = true;
    }
}

/*
 * Array element "index views": zmk_custom_setting_find_array_element hands
 * out a struct zmk_custom_setting * for one (array descriptor, index) pair
 * without registering a real STRUCT_SECTION_ITERABLE entry per element (see
 * struct zmk_custom_setting_array_state in the header). Views are pulled
 * from this small direct-mapped pool and reused for the same (array, index)
 * pair across calls, so a pointer returned earlier keeps working correctly
 * (including any temp_slot it owns) even if other lookups happened in
 * between - this matters for callers like test_temporary_override_pool that
 * hold onto array element pointers across several calls.
 *
 * Pool size is bounded by CONFIG_ZMK_CUSTOM_SETTINGS_ARRAY_VIEW_POOL_SIZE;
 * it only needs to cover how many distinct array elements are referenced at
 * once (RPC handling, list enumeration, tests), not array length itself.
 */
struct zmk_custom_setting_array_view_slot {
    bool in_use;
    /* A view is a runtime-built RAM instance of the (normally const/flash)
     * struct zmk_custom_setting, so it embeds its own state block; the only
     * view state that actually matters is the TEMPORARY_ACTIVE flag +
     * temp_slot (element values/dirty/has_persistent live in the shared
     * array_state). */
    struct zmk_custom_setting_state state;
    struct zmk_custom_setting view;
};

static struct zmk_custom_setting_array_view_slot
    array_view_pool[CONFIG_ZMK_CUSTOM_SETTINGS_ARRAY_VIEW_POOL_SIZE];

static struct zmk_custom_setting *
array_view_acquire(const struct zmk_custom_setting *array_descriptor, uint32_t index) {
    struct zmk_custom_setting_array_view_slot *free_slot = NULL;

    for (size_t i = 0; i < ARRAY_SIZE(array_view_pool); i++) {
        struct zmk_custom_setting_array_view_slot *slot = &array_view_pool[i];
        if (slot->in_use && slot->view.array_state == array_descriptor->array_state &&
            slot->view.array_index == index) {
            return &slot->view;
        }
        if (!free_slot && !slot->in_use) {
            free_slot = slot;
        }
    }

    if (!free_slot) {
        /* Pool exhausted: recycle slot 0. Before overwriting it, release any
         * temporary override the evicted view still owns. Ownership in
         * temp_slots is tracked by view pointer, so without this the evicted
         * element's temp slot would be leaked forever (in_use, but its owner
         * address is about to be reused for a different element) and could
         * later be aliased by owner-pointer to the new element that reuses
         * this same view address. A caller still holding a stale pointer for
         * the evicted (array, index) will observe the override cleared along
         * with the value being redirected to the new element - an inherent
         * limitation of holding a pointer past pool eviction. */
        free_slot = &array_view_pool[0];
        clear_temporary_locked(&free_slot->view);
    }

    free_slot->in_use = true;
    free_slot->view = *array_descriptor;
    free_slot->view.array_index = index;
    free_slot->view.array_state = array_descriptor->array_state;
    free_slot->view.default_value = NULL;
    /* Redirect the copied descriptor's state pointer away from the array
     * descriptor's own state block to this view's embedded one, then reset
     * it. */
    free_slot->state = (struct zmk_custom_setting_state){.temp_slot = -1};
    free_slot->view.state = &free_slot->state;
    return &free_slot->view;
}

/* Non-static: the core flag helpers (set_setting_dirty/setting_is_dirty/
 * setting_has_persistent_value/set_setting_has_persistent_value in
 * custom_settings.c) call these for an array element. Declared in
 * custom_settings_internal.h. */
bool *array_dirty_slot(const struct zmk_custom_setting *setting) {
    return &setting->array_state->dirty[setting->array_index];
}

bool *array_has_persistent_slot(const struct zmk_custom_setting *setting) {
    return &setting->array_state->has_persistent[setting->array_index];
}

const struct zmk_custom_setting *zmk_custom_setting_find_array(const char *custom_subsystem_id,
                                                               const char *key) {
    ZMK_CUSTOM_SETTING_FOREACH(setting) {
        if (!zmk_custom_setting_is_array(setting)) {
            continue;
        }

        if (custom_subsystem_id && custom_subsystem_id[0] != '\0' &&
            strncmp(setting->custom_subsystem_id, custom_subsystem_id,
                    CONFIG_ZMK_CUSTOM_SETTINGS_CUSTOM_SUBSYSTEM_ID_MAX_LEN) != 0) {
            continue;
        }

        if (strncmp(setting->array_key, key, CONFIG_ZMK_CUSTOM_SETTINGS_KEY_MAX_LEN) == 0) {
            return setting;
        }
    }

    return NULL;
}

const struct zmk_custom_setting *
zmk_custom_setting_find_array_element(const char *custom_subsystem_id, const char *key,
                                      uint32_t index) {
    const struct zmk_custom_setting *array_setting =
        zmk_custom_setting_find_array(custom_subsystem_id, key);
    if (!array_setting || index >= array_setting->array_state->max_size) {
        return NULL;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    struct zmk_custom_setting *view = array_view_acquire(array_setting, index);
    k_mutex_unlock(&custom_settings_lock);

    return view;
}

static int validate_array_size(const struct zmk_custom_setting *setting, uint32_t array_size) {
    if (!zmk_custom_setting_is_array(setting)) {
        return -EINVAL;
    }

    return array_size <= setting->array_state->max_size ? 0 : -ERANGE;
}

/* Clear any active temporary override on array elements at or past
 * new_size. Only live view-pool slots for this array can have an active
 * override (temp_slot lives on the view instance, not in array_state), so
 * this scans the bounded pool instead of the (potentially much larger)
 * array itself. */
static void
clear_temporary_past_size_locked(const struct zmk_custom_setting_array_state *array_state,
                                 uint32_t new_size) {
    for (size_t i = 0; i < ARRAY_SIZE(array_view_pool); i++) {
        struct zmk_custom_setting_array_view_slot *slot = &array_view_pool[i];
        if (slot->in_use && slot->view.array_state == array_state &&
            slot->view.array_index >= new_size) {
            clear_temporary_locked(&slot->view);
        }
    }
}

static void set_array_memory_size_locked(const struct zmk_custom_setting *array_element,
                                         uint32_t array_size) {
    struct zmk_custom_setting_array_state *array_state = array_element->array_state;

    array_state->size = array_size;
    clear_temporary_past_size_locked(array_state, array_size);
}

static void set_array_persistent_size_locked(const struct zmk_custom_setting *array_element,
                                             uint32_t array_size) {
    array_element->array_state->persistent_size = array_size;
}

uint32_t zmk_custom_setting_array_size(const struct zmk_custom_setting *setting) {
    if (!zmk_custom_setting_is_array(setting)) {
        return 0;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    uint32_t array_size = setting->array_state->size;
    k_mutex_unlock(&custom_settings_lock);

    return array_size;
}

uint32_t zmk_custom_setting_array_max_size(const struct zmk_custom_setting *setting) {
    return zmk_custom_setting_is_array(setting) ? setting->array_state->max_size : 0;
}

static int array_size_storage_name(const struct zmk_custom_setting *setting, char *name,
                                   size_t name_size) {
    if (!zmk_custom_setting_is_array(setting)) {
        return -EINVAL;
    }

    int ret = snprintf(name, name_size, SETTINGS_SUBTREE "/%s/%s/%s", setting->custom_subsystem_id,
                       setting->array_key, ARRAY_SIZE_STORAGE_KEY);
    if (ret < 0 || ret >= name_size) {
        return -ENAMETOOLONG;
    }

    return 0;
}

/* Delete on-flash records for slots at or past array_size. Operates
 * directly on the descriptor's array_state buffer (O(max_size), bounded by
 * the array's own max element count). */
static int delete_inactive_array_values_locked(const struct zmk_custom_setting *array_descriptor,
                                               uint32_t array_size) {
    struct zmk_custom_setting_array_state *array_state = array_descriptor->array_state;

    for (uint32_t index = array_size; index < array_state->max_size; index++) {
        if (!array_state->has_persistent[index]) {
            continue;
        }

        struct zmk_custom_setting *view = array_view_acquire(array_descriptor, index);
        char name[SETTINGS_MAX_NAME_LEN];
        int ret = setting_storage_name(view, name, sizeof(name));
        if (ret < 0) {
            return ret;
        }

        ret = settings_delete(name);
        if (ret != 0 && ret != -ENOENT) {
            return ret;
        }

        array_state->has_persistent[index] = false;
        array_state->dirty[index] = true;
    }

    return 0;
}

/* Save all active elements (indices [0, array_size)) plus the "_size"
 * marker, then delete any now-inactive elements. Operates directly on the
 * descriptor's array_state buffer, so cost is O(array_size) rather than a
 * walk of the full setting registry. Non-static: save_setting_locked
 * (custom_settings.c) calls this directly for an array setting. Declared in
 * custom_settings_internal.h. */
int save_array_locked(const struct zmk_custom_setting *array_descriptor) {
    char size_name[SETTINGS_MAX_NAME_LEN];
    int ret = array_size_storage_name(array_descriptor, size_name, sizeof(size_name));
    if (ret < 0) {
        return ret;
    }

    struct zmk_custom_setting_array_state *array_state = array_descriptor->array_state;
    uint32_t array_size = array_state->size;
    ret = settings_save_one(size_name, &array_size, sizeof(array_size));
    if (ret < 0) {
        return ret;
    }

    for (uint32_t index = 0; index < array_size; index++) {
        struct zmk_custom_setting *view = array_view_acquire(array_descriptor, index);
        char name[SETTINGS_MAX_NAME_LEN];
        ret = setting_storage_name(view, name, sizeof(name));
        if (ret < 0) {
            return ret;
        }

        const void *data;
        size_t len;
        ret = value_to_storage(memory_value_locked(view), &data, &len);
        if (ret < 0) {
            return ret;
        }

        ret = settings_save_one(name, data, len);
        if (ret < 0) {
            return ret;
        }

        array_state->has_persistent[index] = true;
        array_state->dirty[index] = false;
    }

    set_array_persistent_size_locked(array_descriptor, array_size);
    return delete_inactive_array_values_locked(array_descriptor, array_size);
}

int zmk_custom_setting_read_array_by_key(const char *custom_subsystem_id, const char *key,
                                         uint32_t index, struct zmk_custom_setting_value *value) {
    const struct zmk_custom_setting *setting =
        zmk_custom_setting_find_array_element(custom_subsystem_id, key, index);
    if (!setting) {
        return -ENOENT;
    }

    return zmk_custom_setting_read(setting, value);
}

int zmk_custom_setting_write_array_by_key(const char *custom_subsystem_id, const char *key,
                                          uint32_t index,
                                          const struct zmk_custom_setting_value *value,
                                          enum zmk_custom_setting_write_mode mode) {
    const struct zmk_custom_setting *setting =
        zmk_custom_setting_find_array_element(custom_subsystem_id, key, index);
    if (!setting) {
        return -ENOENT;
    }

    return zmk_custom_setting_write(setting, value, mode);
}

int zmk_custom_setting_write_array_element(const struct zmk_custom_setting *const_setting,
                                           const struct zmk_custom_setting_value *value,
                                           uint32_t array_size,
                                           enum zmk_custom_setting_write_mode mode) {
    if (!const_setting || !value) {
        return -EINVAL;
    }

    struct zmk_custom_setting *setting = (struct zmk_custom_setting *)const_setting;
    if (!zmk_custom_setting_is_array(setting) || setting->array_index >= array_size) {
        return -EINVAL;
    }

    int ret = validate_array_size(setting, array_size);
    if (ret < 0) {
        return ret;
    }

    ret = zmk_custom_setting_validate(setting, value);
    if (ret < 0) {
        return ret;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    set_array_memory_size_locked(setting, array_size);

    ret = write_value_locked(setting, value, mode);

    k_mutex_unlock(&custom_settings_lock);

    if (ret == 0) {
        raise_setting_changed(setting, mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST
                                           ? ZMK_CUSTOM_SETTING_CHANGED_SAVED
                                           : ZMK_CUSTOM_SETTING_CHANGED_VALUE_UPDATED);
    }

    return ret;
}

int zmk_custom_setting_array_push_back(const struct zmk_custom_setting *setting,
                                       const struct zmk_custom_setting_value *value,
                                       enum zmk_custom_setting_write_mode mode) {
    if (!setting || !value || !zmk_custom_setting_is_array(setting)) {
        return -EINVAL;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    uint32_t array_size = setting->array_state->size;
    uint32_t array_max_size = setting->array_state->max_size;
    k_mutex_unlock(&custom_settings_lock);

    if (array_size >= array_max_size) {
        return -ERANGE;
    }

    const struct zmk_custom_setting *tail = zmk_custom_setting_find_array_element(
        setting->custom_subsystem_id, setting->array_key, array_size);
    if (!tail) {
        return -ENOENT;
    }

    return zmk_custom_setting_write_array_element(tail, value, array_size + 1, mode);
}

int zmk_custom_setting_array_pop_back(const struct zmk_custom_setting *const_setting,
                                      struct zmk_custom_setting_value *value,
                                      enum zmk_custom_setting_write_mode mode) {
    if (!const_setting || !zmk_custom_setting_is_array(const_setting)) {
        return -EINVAL;
    }

    struct zmk_custom_setting *setting = (struct zmk_custom_setting *)const_setting;

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    uint32_t array_size = setting->array_state->size;
    if (array_size == 0) {
        k_mutex_unlock(&custom_settings_lock);
        return -ENOENT;
    }
    k_mutex_unlock(&custom_settings_lock);

    const struct zmk_custom_setting *tail_const = zmk_custom_setting_find_array_element(
        setting->custom_subsystem_id, setting->array_key, array_size - 1);
    if (!tail_const) {
        return -ENOENT;
    }

    struct zmk_custom_setting *tail = (struct zmk_custom_setting *)tail_const;

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    if (value) {
        copy_value(value, effective_value(tail));
    }

    set_array_memory_size_locked(setting, array_size - 1);
    clear_temporary_locked(tail);

    int ret = 0;
    switch (mode) {
    case ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY:
        break;
    case ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST:
        ret = save_setting_locked(tail);
        break;
    case ZMK_CUSTOM_SETTING_WRITE_MODE_TEMPORARY:
        break;
    default:
        ret = -EINVAL;
        break;
    }

    k_mutex_unlock(&custom_settings_lock);

    if (ret == 0) {
        raise_setting_changed(setting, mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST
                                           ? ZMK_CUSTOM_SETTING_CHANGED_SAVED
                                           : ZMK_CUSTOM_SETTING_CHANGED_VALUE_UPDATED);
    }

    return ret;
}

int zmk_custom_setting_array_insert_at(const struct zmk_custom_setting *setting, uint32_t index,
                                       const struct zmk_custom_setting_value *value,
                                       enum zmk_custom_setting_write_mode mode) {
    if (!setting || !value || !zmk_custom_setting_is_array(setting) ||
        (mode != ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY &&
         mode != ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST)) {
        return -EINVAL;
    }

    int ret = zmk_custom_setting_validate(setting, value);
    if (ret < 0) {
        return ret;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    struct zmk_custom_setting_array_state *array_state = setting->array_state;
    uint32_t array_size = array_state->size;

    if (index > array_size || array_size >= array_state->max_size) {
        k_mutex_unlock(&custom_settings_lock);
        return -ERANGE;
    }

    clear_temporary_past_size_locked(array_state, index);
    if (index < array_size) {
        move_slots(setting, index + 1, index, array_size - index);
    }

    array_store_locked(setting, index, value);
    array_state->dirty[index] = true;
    array_state->size = array_size + 1;
    ret = mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST ? save_array_locked(setting) : 0;
    k_mutex_unlock(&custom_settings_lock);

    if (ret == 0) {
        raise_setting_changed(setting, mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST
                                           ? ZMK_CUSTOM_SETTING_CHANGED_SAVED
                                           : ZMK_CUSTOM_SETTING_CHANGED_VALUE_UPDATED);
    }

    return ret;
}

int zmk_custom_setting_array_remove_at(const struct zmk_custom_setting *setting, uint32_t index,
                                       struct zmk_custom_setting_value *out_value,
                                       enum zmk_custom_setting_write_mode mode) {
    if (!setting || !zmk_custom_setting_is_array(setting) ||
        (mode != ZMK_CUSTOM_SETTING_WRITE_MODE_MEMORY &&
         mode != ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST &&
         mode != ZMK_CUSTOM_SETTING_WRITE_MODE_TEMPORARY)) {
        return -EINVAL;
    }

    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    struct zmk_custom_setting_array_state *array_state = setting->array_state;
    uint32_t array_size = array_state->size;

    if (index >= array_size) {
        k_mutex_unlock(&custom_settings_lock);
        return -ENOENT;
    }

    if (out_value) {
        struct zmk_custom_setting *removed_view = array_view_acquire(setting, index);
        copy_value(out_value, effective_value(removed_view));
    }
    clear_temporary_past_size_locked(array_state, index);

    /* Shift [index + 1, array_size) one slot earlier over the single
     * contiguous buffer instead of requiring N individual element writes. */
    uint32_t move_count = array_size - index - 1;
    if (move_count > 0) {
        move_slots(setting, index, index + 1, move_count);
    }

    array_state->size = array_size - 1;
    array_state->dirty[array_size - 1] = true;

    int ret = mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST ? save_array_locked(setting) : 0;
    k_mutex_unlock(&custom_settings_lock);

    if (ret == 0) {
        raise_setting_changed(setting, mode == ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST
                                           ? ZMK_CUSTOM_SETTING_CHANGED_SAVED
                                           : ZMK_CUSTOM_SETTING_CHANGED_VALUE_UPDATED);
    }

    return ret;
}

static void discard_array_element_locked(const struct zmk_custom_setting *view) {
    struct zmk_custom_setting_array_state *array_state = view->array_state;
    uint32_t index = view->array_index;

    if (array_state->has_persistent[index]) {
        /* No RAM-resident persistent_value copy is kept; re-read the
         * persisted value from flash straight into the buffer slot.
         * Discard is a rare, explicit user action, so a flash read here is
         * fine. */
        char name[SETTINGS_MAX_NAME_LEN];
        int ret = setting_storage_name(view, name, sizeof(name));
        if (ret == 0) {
            ret = settings_load_subtree(name);
        }
        if (ret < 0) {
            array_store_locked(view, index, &array_state->defaults[index]);
        }
    } else {
        array_store_locked(view, index, &array_state->defaults[index]);
    }
    array_state->dirty[index] = false;
    clear_temporary_locked(view);
}

static int reset_array_element_locked(const struct zmk_custom_setting *view) {
    struct zmk_custom_setting_array_state *array_state = view->array_state;
    uint32_t index = view->array_index;

    char name[SETTINGS_MAX_NAME_LEN];
    int ret = setting_storage_name(view, name, sizeof(name));
    if (ret < 0) {
        return ret;
    }

    ret = settings_delete(name);
    if (ret == -ENOENT) {
        ret = 0;
    }
    if (ret < 0) {
        return ret;
    }

    array_store_locked(view, index, &array_state->defaults[index]);
    array_state->has_persistent[index] = false;
    array_state->dirty[index] = false;
    clear_temporary_locked(view);
    return 0;
}

static int reset_array_locked(const struct zmk_custom_setting *setting) {
    struct zmk_custom_setting_array_state *state = setting->array_state;
    if (setting->array_index == ZMK_CUSTOM_SETTING_ARRAY_NONE) {
        /* A pending shrink can hide both saved records and defaults. */
        uint32_t end = MAX(state->size, MAX(state->persistent_size, state->default_size));
        for (uint32_t i = 0; i < end; i++) {
            int ret = reset_array_element_locked(array_view_acquire(setting, i));
            if (ret < 0) {
                return ret;
            }
        }
    } else {
        int ret = reset_array_element_locked(setting);
        if (ret < 0) {
            return ret;
        }
    }

    char name[SETTINGS_MAX_NAME_LEN];
    int ret = array_size_storage_name(setting, name, sizeof(name));
    if (ret < 0) {
        return ret;
    }
    ret = settings_delete(name);
    if (ret < 0 && ret != -ENOENT) {
        return ret;
    }
    set_array_persistent_size_locked(setting, state->default_size);
    set_array_memory_size_locked(setting, state->default_size);
    return 0;
}

static void discard_array_locked(const struct zmk_custom_setting *setting) {
    uint32_t size = setting->array_state->persistent_size;
    set_array_memory_size_locked(setting, size);
    if (setting->array_index != ZMK_CUSTOM_SETTING_ARRAY_NONE) {
        discard_array_element_locked(setting);
        return;
    }
    for (uint32_t i = 0; i < size; i++) {
        discard_array_element_locked(array_view_acquire(setting, i));
    }
}

int apply_array_operation(const struct zmk_custom_setting *setting,
                          enum zmk_custom_setting_changed_kind kind, uint32_t *scope_count) {
    k_mutex_lock(&custom_settings_lock, K_FOREVER);
    uint32_t active = setting->array_state->size;
    int ret = 0;
    switch (kind) {
    case ZMK_CUSTOM_SETTING_CHANGED_SAVED:
        if (scope_count) {
            clear_temporary_past_size_locked(setting->array_state, 0);
        } else {
            clear_temporary_locked(setting);
        }
        ret = save_array_locked(setting);
        break;
    case ZMK_CUSTOM_SETTING_CHANGED_DISCARDED:
        discard_array_locked(setting);
        break;
    case ZMK_CUSTOM_SETTING_CHANGED_RESET:
        ret = reset_array_locked(setting);
        break;
    default:
        ret = -EINVAL;
    }
    k_mutex_unlock(&custom_settings_lock);

    if (ret < 0) {
        return ret;
    }
    if (!scope_count) {
        raise_setting_changed(setting, kind);
        return 0;
    }

    /* Scope operations update storage once, even for empty arrays. Keep the
     * original count and change event for each previously active element. */
    *scope_count += active;
    for (uint32_t i = 0; i < active; i++) {
        k_mutex_lock(&custom_settings_lock, K_FOREVER);
        struct zmk_custom_setting *view = array_view_acquire(setting, i);
        k_mutex_unlock(&custom_settings_lock);
        raise_setting_changed(view, kind);
    }
    return 0;
}

/* Non-static: custom_settings_handle_set (custom_settings.c) calls this
 * directly to apply a loaded "_size" record. Declared in
 * custom_settings_internal.h. */
int array_size_from_storage(const struct zmk_custom_setting *array_element, const void *data,
                            size_t len) {
    uint32_t array_size;
    if (len != sizeof(array_size)) {
        return -EINVAL;
    }

    memcpy(&array_size, data, sizeof(array_size));
    int ret = validate_array_size(array_element, array_size);
    if (ret < 0) {
        return ret;
    }

    set_array_persistent_size_locked(array_element, array_size);
    set_array_memory_size_locked(array_element, array_size);
    return 0;
}

/* Non-static: custom_settings_handle_set (custom_settings.c) calls this to
 * recognize a loaded "_size" record. Declared in custom_settings_internal.h. */
bool split_array_size_key(const char *name, char *array_key, size_t array_key_size) {
    size_t name_len = bounded_strlen(name, CONFIG_ZMK_CUSTOM_SETTINGS_KEY_MAX_LEN);
    size_t suffix_len = sizeof("/" ARRAY_SIZE_STORAGE_KEY) - 1;

    if (name_len <= suffix_len ||
        strcmp(&name[name_len - suffix_len], "/" ARRAY_SIZE_STORAGE_KEY) != 0) {
        return false;
    }

    size_t key_len = name_len - suffix_len;
    if (key_len == 0 || key_len >= array_key_size) {
        return false;
    }

    memcpy(array_key, name, key_len);
    array_key[key_len] = '\0';
    return true;
}

/* Split a stored per-element name (e.g. "array_value/2") into its array_key
 * ("array_value") and numeric index (2). Array elements are not individually
 * registered (see ZMK_CUSTOM_SETTING_ARRAY_DEFINE), so
 * custom_settings_handle_set cannot resolve them with a plain
 * zmk_custom_setting_find(name) lookup and needs this to route into
 * zmk_custom_setting_find_array_element instead. Non-static:
 * custom_settings_handle_set (custom_settings.c) calls this to recognize a
 * loaded per-element record. Declared in custom_settings_internal.h. */
bool split_array_element_key(const char *name, char *array_key, size_t array_key_size,
                             uint32_t *index) {
    size_t name_len = bounded_strlen(name, CONFIG_ZMK_CUSTOM_SETTINGS_KEY_MAX_LEN);

    const char *slash = NULL;
    for (size_t i = name_len; i > 0; i--) {
        if (name[i - 1] == '/') {
            slash = &name[i - 1];
            break;
        }
    }
    if (!slash || slash == name) {
        return false;
    }

    const char *index_str = slash + 1;
    size_t index_str_len = &name[name_len] - index_str;
    if (index_str_len == 0) {
        return false;
    }

    uint32_t value = 0;
    for (size_t i = 0; i < index_str_len; i++) {
        if (index_str[i] < '0' || index_str[i] > '9') {
            return false;
        }
        value = value * 10 + (uint32_t)(index_str[i] - '0');
    }

    size_t key_len = (size_t)(slash - name);
    if (key_len == 0 || key_len >= array_key_size) {
        return false;
    }

    memcpy(array_key, name, key_len);
    array_key[key_len] = '\0';
    *index = value;
    return true;
}
