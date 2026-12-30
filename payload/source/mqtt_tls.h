#ifndef MQTT_TLS_H
#define MQTT_TLS_H

#include "mqtt_client.h"

/* TLS for the MQTT connection. hub_daemon carries no BearSSL: a hub_fetch --tunnel process holds the
 * TLS connection to the broker, and mqtt_client.c talks to it over a socket pair. The process ends
 * with either side.
 *
 * mqtt.json: "tls" (off when absent), "tlsVerify" and "tlsCa" (PEM):
 *   verify    the server's certificate chains to the Hub's CA bundle (the default)
 *   ca        it chains to tlsCa, or is that certificate: a broker with a certificate of its own
 *   insecure  any certificate: encryption only
 * verify and ca also check that the certificate names the broker's address. */

struct cJSON;

/* The largest tlsCa a save takes, in bytes */
#define MQTT_TLS_CA_MAX 16384

/* How mqtt.json asks for the connection to be made: NULL for plain TCP. Hands tlsCa to hub_fetch
 * (a file in /tmp), so call it before the settings are used. An unknown tlsVerify is "verify". */
mqtt_secure_fn mqtt_tls_from_config(const struct cJSON *cfg);

/* Why these settings cannot be stored, or NULL */
const char *mqtt_tls_config_error(const struct cJSON *cfg);

#endif /* MQTT_TLS_H */
