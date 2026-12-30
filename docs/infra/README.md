# Multi-session infrastructure (Nomad)

*Work in progress*

With docker compose, a machine runs one simulation session at a time. The Nomad infrastructure runs several: each
session is a Nomad job (`twincr-session.nomad.hcl`, in this folder) with its own NATS, ClickHouse, orchestrator,
configurator, Argus backends and automata, created and stopped by the session manager from Argus.

The services run the same images as with compose (their start and healthcheck scripts are baked in the images), so a
service behaves the same in both.

| | Compose | Nomad infrastructure |
|---|---|---|
| Sessions | one at a time, the services of `docker-compose-session.yaml` | one Nomad job per session |
| Global services | `docker-compose-global-services.yaml` | Nomad jobs: Keycloak, Garage, session manager, plus Postgres, registry, Traefik |
| Session services address | fixed ports (8080, 8082, 8083...) | `https://<public host>/sessions/session-<id>/<service>`, given to Argus when joining |

## Deploy a local cluster

### Prerequisites

- mise (it installs the `nomad` CLI used below, see `mise.toml`).
- Docker: Linux, or Docker Desktop on macOS. With OrbStack installed, macOS uses OrbStack VMs instead (see Settings).
  - On macOS on Apple silicon, the amd64 images (orchestrator, session manager) need Rosetta:
    `softwareupdate --install-rosetta --agree-to-license`, then restart Docker Desktop.
  - Memory: a session reserves about 9 GB and the infrastructure about 2.5 GB: give Docker Desktop at least 12 GB.
- The Twin-CR images, built with compose (`./setup.sh`, or `docker compose build`): they are pushed from there to the
  registry of the cluster.
- `simulators.zip` in the Twin-CR root (the archive the session manager image is built from): it is extracted on every
  node for the sessions.

### Deploy

From Twin-CR (or from a repository including Twin-CR as a submodule: `mise -C Twin-CR run infra`):

```bash
mise run infra
```

It:
1. creates the cluster: a privileged container `twincr_target` (network `twincr_net`, node address 172.28.0.2) running
   Nomad, Consul and Vault, then Traefik, Postgres, a Docker registry, Garage and Keycloak as Nomad jobs
   (`infra/site.yml`);
2. pushes the Twin-CR images to its registry (`mise run infra:push`, also usable alone after a rebuild), and copies the
   third-party images of the sessions there (NATS, ClickHouse and curl, at the versions pinned for compose in
   `docker-compose-dependencies.yaml`): sessions never pull from Docker Hub;
3. deploys the session manager (`infra/apps.yml`, `make -C infra apps`), once its image is in the registry.

A run takes several minutes and can be repeated: it only changes what differs. Rebuilt images are used by the next
sessions (pulled again at each session start).

Stop the cluster with `mise run infra:stop` and restart it with `mise run infra`: its state is kept. Removing the
`twincr_target` container instead loses it (Vault and its certificate authority, Garage data, session manager database).

The infrastructure and the compose stack use the same host ports (443, 8080, 8090): stop one before starting the other.

### Settings

Per machine, in a git-ignored `mise.local.toml` next to `mise.toml` (`[env]` section), all optional:

| Variable | Default | Use |
|---|---|---|
| `TWINCR_INFRA_BACKEND` | `orbstack` on macOS if its CLI is installed, else `docker` | Where the cluster runs |
| `TWINCR_REGISTRY_PORT` | 5000, 5001 on macOS (AirPlay uses 5000) | Host port of the registry |
| `TWINCR_REGISTRY` | `127.0.0.1:<TWINCR_REGISTRY_PORT>` | Registry `infra:push` pushes to |
| `TWINCR_COMPOSE_DIR` | the repository including Twin-CR as a submodule if it has a `docker-compose.yaml`, else Twin-CR | Compose project whose images are pushed |
| `TWINCR_DYNAWO_RULES_DIR` | `dynawo_rules/` of that repository, if any | Extra Dynawo model rules of the session manager |

Ansible variables (`infra/group_vars/all.yml`):
- `base_domain` (`localhost`): Keycloak at `https://keycloak.<base_domain>`, and the admin interfaces (`nomad.`,
  `consul.`, `vault.`, `registry.`, `s3.`). Names under `localhost` are the machine itself (RFC 6761): no DNS or hosts
  entry for a local cluster.
- `public_url` (`https://localhost`): the session manager (`<public_url>/lobby`) and the sessions
  (`<public_url>/sessions/...`).

For a remote cluster, set both to DNS names of its entry point (e.g. `base_domain: twin.example.org` with a wildcard
record `*.twin.example.org`, and `public_url: https://twin.example.org`): every machine running Argus or a browser must
resolve them, through the DNS or hosts entries.

### Remote cluster

Copy `infra/inventories/remote.ini.example` to `infra/inventories/<env>.ini`, set `base_domain` and `public_url`, then
`make -C infra deploy ENV=<env>`, push the images to the registry of that cluster, and `make -C infra apps ENV=<env>`.

On RedHat platforms where Vault is replaced by OpenBao, install OpenBao instead, in the `group_vars` of that
environment:

```yaml
# Tested on RedHat
nomad_version: "2.0.4"
consul_version: "2.0.2"
vault_package: openbao
vault_version: "2.6.4"
```

## Existing Nomad cluster

A cluster that already runs Nomad needs neither the Ansible roles nor Consul and Vault: the session manager runs as
`twincr-session-manager.nomad.hcl` and submits the sessions there. Tested with Nomad 2.1.1.

What the cluster provides:
- On the nodes that host sessions: Linux amd64, the Docker driver, the CNI plugins of the bridge network mode, and the
  content of the `simulators` folder of `simulators.zip` as a read-only host volume of Nomad (`simulators_volume`). On
  the node of the session manager, a writable one for its database (`data_volume`). In the configuration of the client:

  ```hcl
  client {
    host_volume "twincr-simulators" {
      path      = "/opt/twincr/simulators"
      read_only = true
    }
    host_volume "twincr-data" {
      path = "/opt/twincr/session-manager/data"
    }
  }
  ```

  Folders of the node (`simulators_dir`, `data_dir`) work too, if the Docker driver has `volumes { enabled = true }`:
  any job can then mount any folder of the node.
- Memory oversubscription (`nomad operator scheduler set-config -memory-oversubscription=true`). Without it, Nomad
  ignores `memory_max`: the limit of a service is then its reservation, below the peaks of a large grid.
- A Docker registry with the images of the session manager and of the sessions, third-party ones included. To push them
  with a tag to a registry reached over HTTP: `TWINCR_REGISTRY=<host:port> TWINCR_IMAGE_TAG=<tag> mise run infra:push`.
  For one over HTTPS, use `docker tag` and `docker push`, with the same names.
- S3 storage (Garage or another) with the buckets `context-library` and `archive`, and its credentials in a Nomad variable:
  `nomad var put -namespace <namespace> nomad/jobs access_key=... secret_key=...`. Every job of the namespace can read
  this path: use a namespace for Twin-CR alone.
- Traefik with its Nomad provider (`providers.nomad`) reading that namespace, for Argus to reach the sessions.
- Keycloak with the realm of `infra/roles/keycloak`.
- The HTTP API of Nomad (`nomad_addr`) reachable from the container of the session manager. With HTTPS and a private
  certificate authority, set `nomad_ca_cert`: the certificate is always verified, so the host of `nomad_addr` must be in
  it. Client certificates (`verify_https_client`) are not supported.
- If ACLs are enabled, a policy for the session manager. It uses the workload identity of its job, no token is stored:

  ```hcl
  # policy.hcl
  namespace "twincr" {
    capabilities = ["parse-job", "submit-job", "read-job", "list-jobs", "read-logs"]
  }
  host_volume "twincr-simulators" {
    policy = "read"
  }
  ```

  ```bash
  nomad acl policy apply -namespace twincr -job session-manager twincr-session-manager policy.hcl
  ```

  The token that submits the session manager itself needs `host_volume "twincr-data" { policy = "write" }`.

```bash
nomad job run -var-file twincr.hcl docs/infra/twincr-session-manager.nomad.hcl
```

with, in `twincr.hcl`:

```hcl
namespace               = "twincr"
image                   = "registry.example.org/session-manager:1.0"
public_url              = "https://twin.example.org"
keycloak_url            = "http://10.0.0.1:8081"
s3_host                 = "10.0.0.1"
data_volume             = "twincr-data"  # Its database
nomad_addr              = "https://10.0.0.1:4646"
nomad_ca_cert           = <<EOT
-----BEGIN CERTIFICATE-----
...
-----END CERTIFICATE-----
EOT
session_auto_stop_delay = "600"

# Variables of twincr-session.nomad.hcl, for every session
session_job_variables = <<EOT
registry          = "registry.example.org"
image_tag         = "1.0"
garage_endpoint   = "http://10.0.0.1:3900"
service_provider  = "nomad"
secrets_provider  = "nomad"
simulators_volume = "twincr-simulators"
constraints       = { "attr.cpu.arch" = "amd64" }
EOT
```

The keys of `constraints` are node attributes without `${}`. With `data_dir` instead of `data_volume`, tie the session
manager to a node: `constraints = { "node.unique.name" = "node1" }`.

## Access

### Argus

In the Argus config (`config.json` in its config folder, e.g. on macOS
`~/Library/Application Support/com.twincr.com.twincr.argus/config.json`):
- `keycloak_url`: `https://keycloak.localhost` (default; remote cluster: `https://keycloak.<base_domain>`), the "Sign in"
  button. Compose is the "Local compose" button (`keycloak_dev_url`, development only)
- `session_manager_url`: `http://localhost:8090` (default) or `https://localhost/lobby`

An existing `config.json` keeps its values: edit it after an upgrade. The login opens Keycloak in the browser.

Predefined users (development only, the password is the user name):

| User | Roles |
|---|---|
| `alice` | creates templates and sessions |
| `bob` | joins sessions as game master |
| `john` | everything, plus the `infra_admin` role (administration of the infrastructure) |

### Services and interfaces

| Service | Address | Notes |
|---|---|---|
| Keycloak | `https://keycloak.localhost` | Admin console `https://keycloak.localhost/admin` (master realm admin: Vault `secret/keycloak`) |
| Session manager | `https://localhost/lobby`, `http://localhost:8090` | API docs: `http://localhost:8090/docs` (not behind `/lobby`) |
| Services of a session | `https://localhost/sessions/session-<id>/{argus-scada,argus-gm,twincr-core,configurator-client,clickhouse}` | ClickHouse query page: `.../clickhouse/play`, with `https://localhost/sessions/session-<id>/clickhouse/` in its URL field |
| Nomad UI | `http://localhost:4646/ui` | Token: `docker exec twincr_target cat /etc/nomad.d/nomad.token` |
| Consul UI | `http://localhost:8500/ui` | Health checks of every service, sessions included |
| Vault UI | `http://localhost:8200/ui` | Root token: `/etc/vault.d/vault.creds` in `twincr_target` |
| Traefik dashboard | `http://localhost:8080/dashboard/` | All routes, sessions included |
| Registry | `http://localhost:5001/v2/_catalog` (5000 on Linux) | Images used by the sessions |

The HTTPS certificate is issued by the certificate authority of the cluster (Vault), not trusted by default. To trust it
(optional, browsers otherwise ask to accept it): get it from `http://localhost:8200/v1/pki/ca/pem`, then on macOS
`security add-trusted-cert -r trustRoot -k ~/Library/Keychains/login.keychain-db <file>` (no sudo needed). It changes if
the cluster is recreated.

Interactive API docs behind a path (`.../configurator-client/docs`, the Swagger pages of the Argus backends) do not
load: they request their files at the root. The admin interfaces also have host names (`https://nomad.localhost`...).

## Contexts (templates)

A session starts from a context: a `config.toml` and its input files, stored in Garage (bucket `context-library`,
`CONTEXTS/<context id>/DATA/`). Create it as a template of the session manager:
- from Argus: lobby, new template;
- or through the session manager API, e.g. with a `config.toml` and its files as they are (`.../examples/Nordic`, after
  its `cfg.sh` if it has one):
  `POST /templates/new_template_expert` (multipart: `template_name`, `folder_id`, `config_toml_file`, `files` and their
  `relative_paths`), with a Keycloak token of the `session-manager-client` client (see `http://localhost:8090/docs`).

The context id is the `uuid` of the template.

## Sessions

### From Argus

1. Lobby: create a session from a template, then launch it. The session manager submits the Nomad job `session-<id>`
   and returns once the session is initialized and its services answer (about 20 s, up to a minute when images are
   pulled).
2. Join it with one of its keys (game master, operator, or golden key): Argus connects to the services of the session.
3. Start the simulation from Argus.
4. At the end of the simulation, or if the orchestrator crashes, the simulation is archived (bucket `archive`) and the
   session stays up: its services and logs remain available.
   With the Ansible variable `session_auto_stop_delay` (seconds, not set by default), it is then stopped after that delay,
   which frees its resources. Only once the archive is confirmed: if it failed, the session stays up.
5. Stop it from the lobby: archive if not done yet, then the job is stopped (its logs stay in Nomad until garbage
   collected). Deleting the session removes the job.

### With the Nomad CLI (development)

Sessions started this way are unknown to the session manager.

```bash
export NOMAD_ADDR=http://localhost:4646
export NOMAD_TOKEN=$(docker exec twincr_target cat /etc/nomad.d/nomad.token)

nomad job run -var session_id=session-test -var context_id=<context id> docs/infra/twincr-session.nomad.hcl
# Optional: -var config_path=config.toml -var scenario_id=<DSL file of the context>
curl https://localhost/sessions/session-test/configurator-client/start   # Start the simulation
nomad job stop session-test          # Stop (add -purge to remove the job)
```

### Follow and debug

```bash
nomad job status session-<id>                         # Allocation of the session and its tasks
nomad alloc status <alloc>                            # Task events, ports
nomad alloc logs [-stderr] <alloc> <task>             # twincr-core, configurator-client, argus-scada...
nomad alloc exec -task <task> <alloc> <command>
curl http://localhost:8500/v1/health/checks/session-session-<id>-<service>   # Health of a service
```

The Argus backends of a session have no fixed port: `nomad alloc status <alloc>` shows them (on 172.28.0.2, not
reachable from macOS, where a relay container on the `twincr_net` network can publish one).

## Sizing a session

The services of a session reserve memory and CPU in the cluster; a session is placed once a node has enough free, else
it waits (shown in the Argus lobby). The defaults of the session job are sized for a large (French) grid: about 9 GB
reserved per session. A context can lower (or raise) them in its
`config.toml`, per service (task of the session job: `nats`, `clickhouse`, `twincr-core`, `configurator-client`,
`argus-scada`, `argus-gm`, `automata`):

```toml
[resources.twincr-core]
memory = 1024          # MB reserved (placement); memory_max: MB limit (default: at least memory); cpu: MHz

[resources.argus-scada]
memory = 1024
java_opts = "-Xmx1g"   # argus-scada, argus-gm: JVM options
```

The examples (`4Bus`, `IEEE14`, `Nordic`) set small values: two sessions fit on a 12 GB machine. The session manager
reads these tables at launch (ignored by docker compose).

To place more sessions without editing the contexts, `memory_reservation` of the session job (in
`SESSION_JOB_VARIABLES`) reserves only a share of these values, e.g. 0.55: about 5 GB per session by default. The limits
do not change, so a session can still use the free memory of its node. The risk: if the sessions of a node need more than
it has, the kernel kills one of their services, and that simulation is lost. On a node without swap nothing softens such
a peak: keep 1 there until the peak of a session is measured on your largest grid, from its launch to its archive (`nomad
alloc status -stats <alloc>` gives the use at one moment). The peaks of the sessions of a node must fit in its memory.

## Troubleshooting

- `exec /bin/sh: exec format error` when building or running amd64 images on macOS: Rosetta is missing (see
  prerequisites).
- A session does not start: `nomad job status session-<id>`, then the events and logs of its failed task. A session
  needs about 9 GB of free memory in the cluster.
- After `mise run infra`, the session manager is unreachable for a few seconds while its health check passes.
