/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_err.h>

#include "provision_session.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Run Assisted Claiming over BLE + Claiming Service HTTPS.
 * The claim protobuf is linked from esp_rainmaker when assisted claim is on,
 * otherwise the example compiles that pb-c file itself. */
esp_err_t app_provision_claim_perform(app_provision_session_t *session);

#ifdef __cplusplus
}
#endif
