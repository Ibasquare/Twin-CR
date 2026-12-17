#!/bin/bash
#
# Copyright (c) 2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
#
# Daily backup of what the playbook cannot rebuild: the Postgres databases (users, sessions), the Vault snapshot,
# the HashiCorp configs and tokens, the Nomad server state and the session manager database. Garage objects are not
# included (large). The archives contain secrets: copy them off the server.

# No set -e: a failing step must not prevent the others, a partial backup beats none (exit code 1 if any step failed)
set -uo pipefail
umask 077

DEST=/opt/twincr/backups
STAMP=$(date +%Y%m%d-%H%M%S)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$DEST"
STATUS=0

# Postgres: every database and role, through the local socket of the container (no password needed)
PG=$(docker ps -qf name=^postgres- | head -n1)
docker exec -u postgres "$PG" sh -c 'pg_dumpall -U "$POSTGRES_USER"' > "$WORK/postgres.sql" || { echo "postgres dump failed" >&2; STATUS=1; rm -f "$WORK/postgres.sql"; }

# Vault: raft snapshot, with the root token of the credentials file
set -a
. /etc/vault.d/vault.creds || STATUS=1
set +a
VAULT_ADDR=http://127.0.0.1:8200 vault operator raft snapshot save "$WORK/vault.snap" || { echo "vault snapshot failed" >&2; STATUS=1; rm -f "$WORK/vault.snap"; }

# tar returns 1 when a file is missing or changes while read, but still writes the others
tar -czf "$DEST/twincr-$STAMP.tar.gz" \
    -C / etc/vault.d etc/nomad.d etc/consul.d opt/nomad/server opt/twincr/session-manager/data \
    -C "$WORK" $(cd "$WORK" && ls postgres.sql vault.snap 2>/dev/null) || STATUS=1

# Keep the 14 most recent archives
ls -1t "$DEST"/twincr-*.tar.gz | tail -n +15 | xargs -r rm -f

exit $STATUS
