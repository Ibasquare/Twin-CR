/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

use serde::{de::DeserializeOwned, Serialize};
use std::marker::PhantomData;
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::{mpsc, oneshot, watch};

use crate::common::utils::http_client::HealthStrategy;

use super::actor;
use super::command::Command;
use super::error::{Error, Result};
use super::status::ServerStatus;
use super::task::Task;

/// Time limit of the HTTP client of a backend: one deadline from the sending of a request until the head of its
/// answer, then for each read of the body. No limit on the whole request: a stream is a request that lasts as long
/// as the session, and a limit on the whole request cut every stream when it was reached.
const READ_LIMIT: Duration = Duration::from_secs(60);

fn backend_client(read_limit: Duration) -> reqwest::Result<reqwest::Client> {
    reqwest::Client::builder()
        .pool_max_idle_per_host(100)
        .pool_idle_timeout(Duration::from_secs(90))
        .read_timeout(read_limit)
        .danger_accept_invalid_certs(true)
        .dns_resolver(crate::common::utils::localhost_resolver::LocalhostResolver)
        .no_proxy()
        .build()
}

mod private {
    pub trait Sealed {}
}
pub trait ClientState: private::Sealed {}

#[derive(Debug)]
pub struct Unconfigured;
#[derive(Debug)]
pub struct Disconnected;
#[derive(Debug)]
pub struct Connected {
    pub status: watch::Receiver<ServerStatus>,
    pub(crate) sender: mpsc::Sender<Command>,
}

// Type-safe pattern
impl private::Sealed for Unconfigured {}
impl ClientState for Unconfigured {}
impl private::Sealed for Disconnected {}
impl ClientState for Disconnected {}
impl private::Sealed for Connected {}
impl ClientState for Connected {}

#[derive(Debug)]
pub struct Client<S: ClientState> {
    pub(crate) url: Option<String>,
    pub(crate) state: S,
}

pub trait HasUrlExt {
    fn url(&self) -> &str;
}

impl Default for Client<Unconfigured> {
    fn default() -> Self {
        Self {
            url: None,
            state: Unconfigured,
        }
    }
}

impl Client<Unconfigured> {
    pub fn with_url(url: impl Into<String>) -> Client<Disconnected> {
        Client {
            url: Some(url.into()),
            state: Disconnected,
        }
    }
}

impl HasUrlExt for Client<Disconnected> {
    fn url(&self) -> &str {
        self.url
            .as_ref()
            .expect("URL must be set in Disconnected state")
    }
}

impl Client<Disconnected> {
    pub async fn connect_with_strategy(
        self,
        strategy: Arc<dyn HealthStrategy>,
    ) -> Result<Client<Connected>> {
        let client = backend_client(READ_LIMIT)
            .map_err(|e| Error::from_reqwest(e, self.url().to_string()))?;

        let (status_tx, status) = watch::channel(ServerStatus::Connecting);
        let (sender, cmd_rx) = mpsc::channel::<Command>(1024);

        let base_url = self.url().to_string();
        tokio::spawn(async move {
            actor::run_scada_actor(client, base_url, status_tx, cmd_rx, strategy).await;
        });

        Ok(Client {
            url: self.url,
            state: Connected { sender, status },
        })
    }
}

impl HasUrlExt for Client<Connected> {
    fn url(&self) -> &str {
        self.url
            .as_ref()
            .expect("URL must be set in Connected state")
    }
}

pub struct TypedSseReceiver<T> {
    pub req_id: String,
    raw_rx: mpsc::Receiver<Result<bytes::Bytes>>,
    _marker: PhantomData<T>,
}

impl<T: DeserializeOwned> TypedSseReceiver<T> {
    pub async fn recv(&mut self) -> Option<Result<T>> {
        match self.raw_rx.recv().await {
            Some(Ok(bytes)) => {
                let parsed =
                    serde_json::from_slice::<T>(&bytes).map_err(|e| Error::DataFormatError {
                        reason: e.to_string(),
                    });
                Some(parsed)
            }
            Some(Err(e)) => Some(Err(e)),
            None => None,
        }
    }
}

impl Client<Connected> {
    pub fn get_current_status(&self) -> ServerStatus {
        *self.state.status.borrow()
    }

    pub async fn cancel_request(&self, req_id: String) -> Result<()> {
        self.state
            .sender
            .send(Command::Cancel { req_id })
            .await
            .map_err(|_| Error::ActorClosed)
    }

    /// Helper trait to avoid duplicating the send logic
    async fn send_cmd(
        &self,
        req_id: String,
        cmd_builder: impl FnOnce(String, oneshot::Sender<Result<(u16, bytes::Bytes)>>) -> Command,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        let (tx, rx) = oneshot::channel();
        self.state
            .sender
            .send(cmd_builder(req_id.clone(), tx))
            .await
            .map_err(|_| Error::ActorClosed)?;
        Ok(rx)
    }

    pub async fn get(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        self.send_cmd(req_id, |id, tx| Command::Get {
            req_id: id,
            endpoint: endpoint.into(),
            responder: tx,
        })
        .await
    }

    pub async fn delete(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        self.send_cmd(req_id, |id, tx| Command::Delete {
            req_id: id,
            endpoint: endpoint.into(),
            responder: tx,
        })
        .await
    }

    pub async fn post<B: Serialize>(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
        body: &B,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        let body_bytes = serde_json::to_vec(body).map_err(|e| Error::DataFormatError {
            reason: e.to_string(),
        })?;
        self.send_cmd(req_id, |id, tx| Command::Post {
            req_id: id,
            endpoint: endpoint.into(),
            body: bytes::Bytes::from(body_bytes),
            responder: tx,
        })
        .await
    }

    pub async fn put<B: Serialize>(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
        body: &B,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        let body_bytes = serde_json::to_vec(body).map_err(|e| Error::DataFormatError {
            reason: e.to_string(),
        })?;
        self.send_cmd(req_id, |id, tx| Command::Put {
            req_id: id,
            endpoint: endpoint.into(),
            body: bytes::Bytes::from(body_bytes),
            responder: tx,
        })
        .await
    }

    pub async fn put_multipart(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
        form: reqwest::multipart::Form,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        self.send_cmd(req_id, |id, tx| Command::PutMultipart {
            req_id: id,
            endpoint: endpoint.into(),
            form,
            responder: tx,
        })
        .await
    }

    pub async fn post_multipart(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
        form: reqwest::multipart::Form,
    ) -> Result<oneshot::Receiver<Result<(u16, bytes::Bytes)>>> {
        self.send_cmd(req_id, |id, tx| Command::PostMultipart {
            req_id: id,
            endpoint: endpoint.into(),
            form,
            responder: tx,
        })
        .await
    }

    pub async fn sse(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
    ) -> Result<mpsc::Receiver<Result<bytes::Bytes>>> {
        let (tx, rx) = mpsc::channel(32);
        let cmd = Command::Sse {
            req_id: req_id.clone(),
            endpoint: endpoint.into(),
            event_sender: tx,
        };
        self.state
            .sender
            .send(cmd)
            .await
            .map_err(|_| Error::ActorClosed)?;
        Ok(rx)
    }

    pub fn disconnect(self) -> Client<Disconnected> {
        Client {
            url: self.url,
            state: Disconnected,
        }
    }

    pub fn parse_standard_json<T: DeserializeOwned>(
        status: u16,
        bytes: &[u8],
        endpoint: impl Into<String>,
    ) -> Result<T> {
        if !(200..300).contains(&status) {
            return Err(Error::HttpError {
                status,
                endpoint: endpoint.into(),
                message: "Request failed".into(),
            });
        }
        serde_json::from_slice(bytes).map_err(|e| Error::DataFormatError {
            reason: e.to_string(),
        })
    }

    pub fn parse_with_api_error<T: DeserializeOwned>(
        status: u16,
        bytes: &[u8],
        endpoint: impl Into<String>,
    ) -> Result<T> {
        if !(200..300).contains(&status) {
            let body_val: serde_json::Value = serde_json::from_slice(bytes).unwrap_or_else(
                |_| serde_json::json!({ "raw": String::from_utf8_lossy(bytes).into_owned() }),
            );
            return Err(Error::ApiError {
                status,
                endpoint: endpoint.into(),
                body: body_val,
            });
        }
        serde_json::from_slice(bytes).map_err(|e| Error::DataFormatError {
            reason: e.to_string(),
        })
    }

    pub async fn get_active_tasks(&self) -> Result<Vec<Task>> {
        let (tx, rx) = oneshot::channel();
        self.state
            .sender
            .send(Command::GetTasks { responder: tx })
            .await
            .map_err(|_| Error::ActorClosed)?;
        rx.await.map_err(|_| Error::ActorClosed)
    }

    pub async fn wait_for_response<T: DeserializeOwned>(
        rx: oneshot::Receiver<Result<(u16, bytes::Bytes)>>,
        endpoint: impl Into<String>,
    ) -> Result<T> {
        let endpoint_str = endpoint.into();
        let actor_res = rx.await.map_err(|_| Error::ActorClosed)?;
        let (status, bytes) = actor_res?;
        Self::parse_standard_json(status, &bytes, endpoint_str)
    }

    pub async fn wait_for_raw_response(
        rx: oneshot::Receiver<Result<(u16, bytes::Bytes)>>,
        endpoint: impl Into<String>,
    ) -> Result<Vec<u8>> {
        let endpoint_str = endpoint.into();
        let actor_res = rx.await.map_err(|_| Error::ActorClosed)?;
        let (status, bytes) = actor_res?;

        if !(200..300).contains(&status) {
            return Err(Error::HttpError {
                status,
                endpoint: endpoint_str,
                message: "Request failed".into(),
            });
        }

        Ok(bytes.to_vec())
    }

    pub async fn listen_sse_typed<T: DeserializeOwned>(
        &self,
        req_id: String,
        endpoint: impl Into<String>,
    ) -> Result<TypedSseReceiver<T>> {
        let raw_rx = self.sse(req_id.clone(), endpoint).await?;
        Ok(TypedSseReceiver {
            req_id,
            raw_rx,
            _marker: PhantomData,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use futures_util::StreamExt;
    use std::time::Instant;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    const READ: Duration = Duration::from_secs(1);

    /// What the server does once it has read the request.
    enum Answer {
        /// An event stream: `events` events, one every `every`, then the end of the stream or, with
        /// `then_silent`, nothing more on a connection kept open.
        Events {
            events: usize,
            every: Duration,
            then_silent: bool,
        },
        /// Nothing, on a connection kept open.
        Nothing,
    }

    /// A server that takes one request; returns the URL to ask.
    async fn server(answer: Answer) -> String {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let url = format!("http://{}/time", listener.local_addr().unwrap());
        tokio::spawn(async move {
            let (mut socket, _) = listener.accept().await.unwrap();
            let mut request = [0u8; 2048];
            let _ = socket.read(&mut request).await;
            if let Answer::Events {
                events,
                every,
                then_silent,
            } = answer
            {
                let head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n";
                socket.write_all(head.as_bytes()).await.unwrap();
                for time in 0..events {
                    tokio::time::sleep(every).await;
                    let event = format!("data: {{\"current_time\": {time}}}\n\n");
                    let chunk = format!("{:X}\r\n{event}\r\n", event.len());
                    if socket.write_all(chunk.as_bytes()).await.is_err() {
                        return;
                    }
                }
                if !then_silent {
                    let _ = socket.write_all(b"0\r\n\r\n").await;
                    return;
                }
            }
            // Silent, the connection kept open for longer than any test waits
            tokio::time::sleep(Duration::from_secs(10)).await;
        });
        url
    }

    /// The events read from the stream, and whether it ended by an error.
    async fn read_events(client: &reqwest::Client, url: &str) -> (usize, bool) {
        let mut body = client.get(url).send().await.unwrap().bytes_stream();
        let mut text = String::new();
        while let Some(chunk) = body.next().await {
            match chunk {
                Ok(bytes) => text.push_str(&String::from_utf8_lossy(&bytes)),
                Err(_) => return (text.matches("data:").count(), true),
            }
        }
        (text.matches("data:").count(), false)
    }

    #[tokio::test]
    async fn a_stream_that_keeps_sending_lasts_longer_than_the_read_limit() {
        // 15 events over 1.5 s, read with a limit of 1 s
        let url = server(Answer::Events {
            events: 15,
            every: Duration::from_millis(100),
            then_silent: false,
        })
        .await;
        let client = backend_client(READ).unwrap();

        assert_eq!(read_events(&client, &url).await, (15, false));
    }

    #[tokio::test]
    async fn a_stream_that_goes_silent_is_given_up_at_the_read_limit() {
        let url = server(Answer::Events {
            events: 2,
            every: Duration::from_millis(50),
            then_silent: true,
        })
        .await;
        let client = backend_client(READ).unwrap();

        let started = Instant::now();
        assert_eq!(read_events(&client, &url).await, (2, true));
        assert!(started.elapsed() < Duration::from_secs(5));
    }

    #[tokio::test]
    async fn a_request_never_answered_fails_at_the_read_limit() {
        let url = server(Answer::Nothing).await;
        let client = backend_client(READ).unwrap();

        let started = Instant::now();
        assert!(client.get(&url).send().await.is_err());
        assert!(started.elapsed() < Duration::from_secs(5));
    }
}
