# Nomad job of the session manager on an existing Nomad cluster (see README.md, Existing Nomad cluster). The infrastructure
# of this repository deploys its own instead (infra/roles/session_manager).
#
# It submits the session jobs with its workload identity (no token to store): if ACLs are enabled, that identity needs the
# policy given in README.md.

variable "datacenters" {
  type    = list(string)
  default = ["dc1"]
}

variable "namespace" {
  type        = string
  default     = "default"
  description = "Also that of the sessions"
}

variable "constraints" {
  type        = map(string)
  default     = {}
  description = "Node attributes required, e.g. { \"node.unique.name\" = \"node1\" }: its database is a file of data_dir on its node"
}

variable "service_provider" {
  type        = string
  default     = "nomad"
  description = "Where the service is registered, for Traefik: consul or nomad"
}

variable "s3_secret_path" {
  type        = string
  default     = "nomad/jobs"
  description = "Nomad variable of the S3 credentials (access_key, secret_key). Every job of the namespace can read nomad/jobs, the sessions included"
}

variable "image" {
  type        = string
  description = "Image of the session manager, e.g. registry.example.org/session-manager:1.0"
}

variable "public_url" {
  type        = string
  description = "URL users type: the lobby is at <public_url>/lobby, the sessions at <public_url>/sessions"
}

variable "keycloak_url" {
  type        = string
  description = "Keycloak as reached by the session manager, e.g. http://10.0.0.1:8081"
}

variable "s3_host" {
  type = string
}

variable "s3_port" {
  type    = string
  default = "3900"
}

variable "nomad_addr" {
  type        = string
  default     = "http://$${attr.unique.network.ip-address}:4646"
  description = "HTTP API of Nomad. With HTTPS, its host must be a name or an address of the certificate of Nomad"
}

variable "nomad_ca_cert" {
  type        = string
  default     = ""
  description = "Certificate (PEM) of the authority that signed that of Nomad, if it is not a public one"
}

variable "session_job_variables" {
  type        = string
  description = "Variables of the session jobs (twincr-session.nomad.hcl), one HCL assignment per line"
}

variable "session_auto_stop_delay" {
  type        = string
  default     = ""
  description = "Seconds after which a session whose simulation is over and archived is stopped (empty: never)"
}

variable "session_router_url" {
  type        = string
  default     = ""
  description = "Traefik as reached by the session manager, to wait at launch until the routes of the session are live (empty: not waited)"
}

variable "traefik_entrypoints" {
  type    = string
  default = "web,websecure"
}

variable "traefik_tls" {
  type        = bool
  default     = true
  description = "false if another proxy in front of Traefik ends TLS and reaches it over HTTP"
}

variable "data_dir" {
  type        = string
  default     = "/opt/twincr/session-manager/data"
  description = "Folder of its database on the node, unless data_volume is set"
}

variable "data_volume" {
  type        = string
  default     = ""
  description = "Nomad host volume of its database, in place of data_dir: for the clusters whose Docker driver refuses host folders"
}

variable "memory" {
  type    = number
  default = 512
}

variable "memory_max" {
  type        = number
  default     = 4096
  description = "Creating a template loads its grid: this is for a French one"
}

job "session-manager" {
  datacenters = var.datacenters
  namespace   = var.namespace
  type        = "service"

  group "session-manager" {
    dynamic "constraint" {
      for_each = var.constraints
      content {
        attribute = "$${${constraint.key}}"
        value     = constraint.value
      }
    }

    dynamic "volume" {
      for_each = var.data_volume != "" ? [var.data_volume] : []
      labels   = ["data"]
      content {
        type   = "host"
        source = volume.value
      }
    }

    network {
      port "http" { to = 8090 }
    }

    service {
      name     = "session-manager"
      port     = "http"
      provider = var.service_provider

      tags = [
        "traefik.enable=true",
        "traefik.http.routers.session-manager.rule=Host(`${split("/", var.public_url)[2]}`) && PathPrefix(`/lobby`)",
        "traefik.http.routers.session-manager.entrypoints=${var.traefik_entrypoints}",
        "traefik.http.routers.session-manager.tls=${var.traefik_tls}",
        "traefik.http.routers.session-manager.middlewares=strip-lobby",
        "traefik.http.middlewares.strip-lobby.stripprefix.prefixes=/lobby"
      ]

      check {
        type     = "http"
        path     = "/status"
        interval = "5s"
        timeout  = "5s"
      }
    }

    task "session-manager" {
      driver = "docker"

      # NOMAD_TOKEN: workload identity, valid as long as the allocation
      identity {
        env = true
      }

      template {
        data        = <<EOT
{{ with nomadVar "${var.s3_secret_path}" }}
AWS_ACCESS_KEY_ID="{{ .access_key }}"
AWS_SECRET_ACCESS_KEY="{{ .secret_key }}"
{{ end }}
EOT
        destination = "secrets/s3.env"
        env         = true
      }

      dynamic "template" {
        for_each = var.nomad_ca_cert != "" ? [var.nomad_ca_cert] : []
        content {
          data        = template.value
          destination = "local/nomad-ca.pem"
        }
      }

      dynamic "volume_mount" {
        for_each = var.data_volume != "" ? ["data"] : []
        content {
          volume      = volume_mount.value
          destination = "/data"
        }
      }

      env {
        DB_URL                  = "sqlite:////data/database.db"
        NOMAD_ADDR              = var.nomad_addr
        NOMAD_CACERT            = var.nomad_ca_cert != "" ? "$${NOMAD_TASK_DIR}/nomad-ca.pem" : ""
        KEYCLOAK_INTERNAL_URL   = var.keycloak_url
        GARAGE_HOST             = var.s3_host
        GARAGE_PORT             = var.s3_port
        SESSION_PUBLIC_URL      = "${var.public_url}/sessions"
        SESSION_ROUTER_URL      = var.session_router_url
        SESSION_JOB_VARIABLES   = var.session_job_variables
        SESSION_AUTO_STOP_DELAY = var.session_auto_stop_delay
      }

      config {
        image   = var.image
        ports   = ["http"]
        volumes = var.data_volume == "" ? ["${var.data_dir}:/data"] : []
      }

      resources {
        cpu        = 300
        memory     = var.memory
        memory_max = var.memory_max
      }
    }
  }
}
