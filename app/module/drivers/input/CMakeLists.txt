# Copyright (c) 2020-2023 The ZMK Contributors
# SPDX-License-Identifier: MIT

zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_ZMK_INPUT_MOCK input_mock.c)
zephyr_library_sources_ifdef(CONFIG_INPUT_AI32C_SLIDER input_ai32c_slider.c)
