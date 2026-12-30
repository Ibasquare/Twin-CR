# Session Manager

## Purpose
This micro-service is a backend to handle session CRUDs, and argus client authorization.

### Installation for dev

We describe here the installation process where the other services run with docker and the session-manager is launched manually.

1. Install using UV:
    ```bash
    uv sync
    ```
2. Copy the env-example file in a .env file in the session-manager folder. 
   - Uncomment the following variables and complete SIMULATORS_PATH and EXTRA_RULES_PATH.  
     ```
     # Native runs only (uv, other services in docker): uncomment and adapt.
     # Defaults are the in-container paths used by docker.
     #KEYCLOAK_VERIFY_TLS=false  # [native] Keycloak's host port serves a self-signed cert
     #KEYCLOAK_INTERNAL_URL=https://localhost:8443  # [native] default http://keycloak:8080
     #SIMULATORS_PATH=/home/session-manager/simulators  # [native]
     #EXTRA_RULES_PATH=/home/session-manager/dynawo_rules  # [native]
     ```
   - Set the hosts to "localhost" 
     ```
     GARAGE_HOST=localhost
     CONFIGURATOR_HOST=localhost
     ```
3. Then to run the server :
    ```bash
    uv run uvicorn backend.main:app --host 0.0.0.0 --port 8090
    ```
The tables are created on startup, along with the Root/Users/Common folders of the
template tree. `DB_URL` decides where the database lives; unset, it is
`database.db` in the working directory, so deleting that file resets everything.

### Installation with Docker

1. Copy the env-example file in a .env file in the session-manager folder, and complete it.
2. Use the compose file "docker-compose-session-manager.yaml":
    ```bash
    docker compose -f docker-compose-session-manager.yaml up -d
    ```

Here the compose file sets `DB_URL` to `sqlite:////data/database.db` and mounts the
`session-manager-db` volume there, so templates and sessions survive a rebuild or a
`docker compose down`. To reset the database, either remove the volume:
```bash
docker compose -f docker-compose-session-manager.yaml down -v
```
or delete the file and restart, which re-creates the tables and re-seeds the tree:
```bash
docker compose -f docker-compose-session-manager.yaml exec session-manager rm /data/database.db
docker compose -f docker-compose-session-manager.yaml restart session-manager
```

Note that the uploaded template files live in the garage bucket, not in the
database, so resetting one without the other leaves objects that nothing
references.

### How sessions run

- Without a launcher (docker compose): one session at a time, on the services already running at
  `CONFIGURATOR_CLIENT_ENDPOINT`.
- With a launcher: each session gets its own copy of the session services, so several run at once. `NOMAD_ADDR` selects
  the Nomad one (see [docs/infra](../docs/infra/README.md)).

To run sessions on another platform, subclass `SessionLauncher` (`backend/services/session_launcher.py`): it submits,
follows, locates and stops the services of a session. Then select it where `launcher` is set in
`backend/services/session_service.py`. The states of the sessions, the archive and the readiness checks are shared. The
platform must also route `SESSION_PUBLIC_URL/session-<id>/<service>` to the services of each session (the paths are in
`SESSION_SERVICE_PATHS`), as Argus reaches them there.

### Tests

```bash
uv run --with pytest python -m pytest tests
```

### Using the simulator archive tool
First install the package :

```bash
uv run pip install -e .
```
Then run :
```bash
uv run tools/upload_dynawo.py path/to/your/dynawo.zip
```

The upload script expects a zip name like : dynawo(RTE)?vX.Y.Z(-(.*))?.zip

You can then force the cache resolution using (or just let it get resolved automatically the first time):

```bash
uv run backend/simulator/simulator_cache_handler.py dynawov1.8.1
```

### Troubleshooting

Set `DB_ECHO=1` to log every SQL statement. It is off by default because the
output includes bound parameters, which for access keys means their passwords in
clear, and because it accounts for the large majority of the log volume.
