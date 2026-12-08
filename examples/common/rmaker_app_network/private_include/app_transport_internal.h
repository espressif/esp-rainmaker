/*
   This example code is in the Public Domain (or CC0 licensed, at your option.)

   Unless required by applicable law or agreed to in writing, this
   software is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR
   CONDITIONS OF ANY KIND, either express or implied.
*/
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>
#include <sdkconfig.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the transport-only build
 *
 * Used when network_provisioning is built with CONFIG_NETWORK_PROV_NETWORK_TYPE_NONE:
 * there is no network stack to bring up.
 *
 * @return ESP_OK on success.
 * @return ESP_ERR_NOT_SUPPORTED if the build has a network type.
 */
esp_err_t app_transport_internal_init(void);

/** Start the BLE session
 *
 * Starts the provisioning manager in NETWORK_PROV_MODE_SESSION_ONLY over BLE, without the
 * provisioning endpoints. Endpoints that other modules add from the NETWORK_PROV_INIT and
 * NETWORK_PROV_START events are served on the session.
 *
 * @param[in] pop The Proof of Possession (PoP) pin
 * @param[in] service_name The BLE device name
 * @param[in] mfg_data The manufacturer specific data for the BLE advertisement, or NULL
 * @param[in] mfg_data_len The manufacturer specific data length
 *
 * @return ESP_OK on success.
 * @return error in case of failure.
 */
esp_err_t app_transport_internal_start(const char *pop, const char *service_name,
                                       uint8_t *mfg_data, size_t mfg_data_len);

#if CONFIG_APP_PROV_SECURITY_VERSION_2
/** Set the salt and verifier for Security 2
 *
 * @param[in] salt The salt
 * @param[in] salt_len The salt length
 * @param[in] verifier The verifier
 * @param[in] verifier_len The verifier length
 */
void app_transport_internal_set_salt_verifier(const char *salt, size_t salt_len,
                                              const char *verifier, size_t verifier_len);
#endif

#ifdef __cplusplus
}
#endif
