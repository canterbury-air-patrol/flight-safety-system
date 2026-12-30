#!/bin/bash -e
# No -x, and do not print the config: both put the database password in the
# container log.

CONFIG_FILE=/etc/fss/server.json

# umask: the config holds the database password. jq reads it from the
# environment so that it does not appear in the process list.
(umask 077; jq -n \
    --arg port "${LISTEN_PORT}" \
    --arg ca "/certs/ca.public.pem" \
    --arg priv "/certs/${NAME}.private.pem" \
    --arg pub "/certs/${NAME}.public.pem" \
    --arg crl "${CRL_FILE:-}" \
    --arg host "${DB_HOST}" \
    --argjson db_port "${DB_PORT:-5432}" \
    --arg user "${DB_USER}" \
    --arg db "${DB_NAME}" \
    '{port: ($port|tonumber), ssl: ({ca_public_key: $ca, server_private_key: $priv, server_public_key: $pub} + (if $crl != "" then {crl_file: $crl} else {} end)), postgres: {host: $host, port: $db_port, user: $user, db: $db, pass: ($ENV.DB_PASS // "")}}' \
    > "${CONFIG_FILE}")

ls /certs/

if [ ! -f "/certs/${NAME}.private.pem" ]; then
    (cd /certs/ && ./generate-server.sh $NAME)
fi

fss-server
