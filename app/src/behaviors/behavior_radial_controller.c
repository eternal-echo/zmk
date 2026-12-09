/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_radial_controller

#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <drivers/behavior.h>

#include <dt-bindings/zmk/radial.h>
#include <zmk/behavior.h>
#include <zmk/endpoints.h>
#include <zmk/hid.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata param_values[] = {
    {.display_name = "Dial Click / Hold",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_PRESS},
    {.display_name = "Dial CW (+15 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CW},
    {.display_name = "Dial CCW (-15 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CCW},
    {.display_name = "Dial CW Fine (+5 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CW_FINE},
    {.display_name = "Dial CCW Fine (-5 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CCW_FINE},
    {.display_name = "Dial CW Coarse (+30 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CW_COARSE},
    {.display_name = "Dial CCW Coarse (-30 deg)",
     .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
     .value = DIAL_CCW_COARSE},
};

static const struct behavior_parameter_metadata_set param_metadata_set[] = {{
    .param1_values = param_values,
    .param1_values_len = ARRAY_SIZE(param_values),
}};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = ARRAY_SIZE(param_metadata_set),
    .sets = param_metadata_set,
};

#endif /* IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA) */

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    uint32_t param = binding->param1;

    if (param == RADIAL_CMD_BUTTON_PRESS) {
        LOG_DBG("Radial button press at pos %d", event.position);
        zmk_hid_radial_button_press();
        zmk_hid_radial_rotation_set(0);
        return zmk_endpoint_send_radial_report();
    }

    if (param & RADIAL_CMD_ROTATE_FLAG) {
        int16_t deci_deg = (int16_t)(param & 0xFFFFU);
        LOG_DBG("Radial rotate %d (0.1 deg) at pos %d", deci_deg, event.position);
        zmk_hid_radial_rotation_set(deci_deg);
        int ret = zmk_endpoint_send_radial_report();
        zmk_hid_radial_rotation_set(0);
        return ret;
    }

    LOG_WRN("Unknown radial controller param: 0x%08X", param);
    return -EINVAL;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    uint32_t param = binding->param1;

    if (param == RADIAL_CMD_BUTTON_PRESS) {
        LOG_DBG("Radial button release at pos %d", event.position);
        zmk_hid_radial_button_release();
        zmk_hid_radial_rotation_set(0);
        return zmk_endpoint_send_radial_report();
    }

    /* Relative rotation is impulse-only; nothing to release. */
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_radial_controller_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif
};

#define RADIAL_INST(n)                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                                   \
                            &behavior_radial_controller_driver_api);

DT_INST_FOREACH_STATUS_OKAY(RADIAL_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
