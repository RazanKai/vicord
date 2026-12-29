//! One authenticated Discord connection: REST writes (serialised), REST reads, and the Gateway
//! with its voice control channel. Runs on the tokio runtime; all events are forwarded to the
//! bridge controller thread as `AppMsg::Net`.
use crate::app::{AppMsg, NetMsg};
use client_core::{
	Command, Event,
	auth::{ExpirySlot, Failure, SessionSecret},
};
use discord_api::DiscordApi;
use std::sync::{
	Arc,
	atomic::{AtomicBool, Ordering},
};
use tokio::sync::{mpsc, watch};

pub const WRITE_QUEUE: usize = 16;
pub const VOICE_QUEUE: usize = 64;

pub enum SessionCmd {
	/// A read-type command executed concurrently (`api.execute`).
	Command(Command),
	/// A write-type command serialised in order through the single write worker (`execute_write`).
	Write(Command),
	/// Voice signaling controls for the Gateway task.
	Voice(client_core::voice::Command),
	/// Bounded REST prefetch of the latest message for a DM/group row (one attempt).
	PrefetchPreview {
		channel: model::Id,
	},
	/// Ring / stop-ringing REST write for a DM or group call (unofficial endpoint, one attempt).
	RingCall {
		channel: model::Id,
		request: u64,
		stop: bool,
		recipient: Option<model::Id>,
	},
	/// Attachment send (photo/GIF) staged from the loopback picker page.
	Upload {
		command: Command,
		sources: Vec<discord_api::upload::Source>,
	},
	Shutdown,
}

#[derive(Clone)]
pub struct NetHandle {
	pub connection: u64,
	pub tx: mpsc::UnboundedSender<SessionCmd>,
}

impl NetHandle {
	pub fn send_command(&self, command: Command) {
		let _ = self.tx.send(SessionCmd::Command(command));
	}
	pub fn send_write(&self, command: Command) {
		let _ = self.tx.send(SessionCmd::Write(command));
	}
	pub fn send_voice(&self, control: client_core::voice::Command) {
		let _ = self.tx.send(SessionCmd::Voice(control));
	}
	pub fn prefetch_preview(&self, channel: model::Id) {
		let _ = self.tx.send(SessionCmd::PrefetchPreview { channel });
	}
	pub fn ring_call(&self, channel: model::Id, request: u64, stop: bool, recipient: Option<model::Id>) {
		let _ = self.tx.send(SessionCmd::RingCall {
			channel,
			request,
			stop,
			recipient,
		});
	}
	pub fn send_upload(
		&self,
		command: Command,
		sources: Vec<discord_api::upload::Source>,
	) {
		let _ = self.tx.send(SessionCmd::Upload { command, sources });
	}
	pub fn shutdown(&self) {
		let _ = self.tx.send(SessionCmd::Shutdown);
	}
}

/// Whether an event reports a failure that must end the whole session.
pub fn session_failure(event: &Event) -> Option<Failure> {
	match event {
		Event::Failure(failure) => failure.ends_session().then_some(*failure),
		Event::SendResult {
			result: Err(failure), ..
		} => (*failure != Failure::Capacity && failure.ends_session()).then_some(*failure),
		Event::HistoryFailed { failure, .. } => {
			(*failure != Failure::Capacity && failure.ends_session()).then_some(*failure)
		}
		Event::ReadState(client_core::read_state::Event::Result {
			result: Err(failure), ..
		}) => (failure.ends_session() && *failure != Failure::Capacity).then_some(*failure),
		Event::Invite {
			result: Err(failure), ..
		} => failure.ends_session().then_some(*failure),
		Event::ChannelAction(client_core::channel_actions::Event::Finished {
			result: Err(failure), ..
		}) => failure.ends_session().then_some(*failure),
		Event::GuildFolders(Err(failure)) => failure.ends_session().then_some(*failure),
		Event::Profile {
			result: Err(failure), ..
		} => {
			(*failure != Failure::Capacity && failure.ends_session()).then_some(*failure)
		}
		_ => None,
	}
}

fn voice_control_owner(control: &client_core::voice::Command) -> (model::Id, u64) {
	use client_core::voice::Command as V;
	match control {
		V::AbandonSession {
			channel, request, ..
		}
		| V::ConfirmSession {
			channel, request, ..
		}
		| V::Join {
			channel, request, ..
		}
		| V::Ring { channel, request }
		| V::Leave { channel, request }
		| V::SetMute {
			channel, request, ..
		}
		| V::SetCamera {
			channel, request, ..
		}
		| V::StartStream {
			channel, request, ..
		}
		| V::StopStream {
			channel, request, ..
		}
		| V::WatchStream {
			channel, request, ..
		}
		| V::StopWatching {
			channel, request, ..
		}
		| V::RingRecipient {
			channel, request, ..
		} => (*channel, *request),
		V::Decline { channel } => (*channel, 0),
		V::Sync { channel } => (*channel, 0),
	}
}

/// Spawn a session task. `connection` identifies this attempt so stale messages can be ignored.
pub fn spawn_session(
	runtime: &tokio::runtime::Handle,
	connection: u64,
	generation: u64,
	secret: Arc<SessionSecret>,
	expected_user: Option<model::Id>,
	to_controller: std::sync::mpsc::Sender<AppMsg>,
) -> NetHandle {
	let (tx, rx) = mpsc::unbounded_channel();
	let handle = NetHandle {
		connection,
		tx: tx.clone(),
	};
	runtime.spawn(async move {
		run_session(
			connection,
			generation,
			secret,
			expected_user,
			to_controller,
			rx,
			tx,
		)
		.await;
	});
	handle
}

async fn run_session(
	connection: u64,
	generation: u64,
	secret: Arc<SessionSecret>,
	expected_user: Option<model::Id>,
	to_controller: std::sync::mpsc::Sender<AppMsg>,
	mut commands: mpsc::UnboundedReceiver<SessionCmd>,
	keep_alive: mpsc::UnboundedSender<SessionCmd>,
) {
	let _keep_alive = keep_alive;
	discord_api::ensure_build_number().await;
	let expiry: ExpirySlot = ExpirySlot::default();
	let api = match DiscordApi::new(secret.clone()) {
		Ok(api) => Arc::new(api.reporting_expiry(expiry.clone())),
		Err(failure) => {
			let _ = to_controller.send(AppMsg::Net(NetMsg::Terminal {
				connection,
				generation,
				failure,
				ready: false,
				expiry: None,
			}));
			return;
		}
	};
	api.ensure_installation().await;
	if let Some(failure) = api.stop_reason() {
		let _ = to_controller.send(AppMsg::Net(NetMsg::Terminal {
			connection,
			generation,
			failure,
			ready: false,
			expiry: expiry.get().map(ToString::to_string),
		}));
		return;
	}

	let ready = Arc::new(AtomicBool::new(false));
	let (voice_tx, voice_rx) = mpsc::channel::<client_core::voice::Command>(VOICE_QUEUE);
	let (write_tx, mut write_rx) = mpsc::channel::<Command>(WRITE_QUEUE);
	let (_member_tx, member_rx) =
		watch::channel::<Option<discord_gateway::MemberSubscription>>(None);

	// Gateway task.
	let gateway = {
		let secret = secret.clone();
		let api = api.clone();
		let ready = ready.clone();
		let to_controller = to_controller.clone();
		let emit = move |event: Event| -> Result<(), Failure> {
			if let Some((user, _, _)) = event.ready_navigation() {
				if expected_user.is_some_and(|expected| expected != user.id) {
					return Err(Failure::InvalidCredential);
				}
				ready.store(true, Ordering::Relaxed);
			}
			if matches!(&event, Event::Interaction(_)) {
				return Ok(());
			}
			to_controller
				.send(AppMsg::Net(NetMsg::Event {
					connection,
					generation,
					event,
				}))
				.map_err(|_| Failure::Network)
		};
		tokio::spawn(async move {
			let result = discord_gateway::run_with_voice(
				secret,
				discord_gateway::GATEWAY_URL.to_owned(),
				member_rx,
				voice_rx,
				emit,
			)
			.await;
			let failure = result
				.err()
				.unwrap_or(Failure::Network)
				.protocol_at("Gateway connection: unsupported handshake or event");
			if failure == Failure::Expired {
				api.note_expiry("Gateway close 4004", None);
			}
			api.stop_with(failure);
		})
	};

	// Serialised write worker.
	let writer = {
		let api = api.clone();
		let to_controller = to_controller.clone();
		tokio::spawn(async move {
			while let Some(command) = write_rx.recv().await {
				let throttled_tx = to_controller.clone();
				let event = api
					.execute_write(command, |nonce| {
						let _ = throttled_tx.send(AppMsg::Net(NetMsg::SendThrottled {
							connection,
							nonce: nonce.to_owned(),
						}));
					})
					.await;
				let failure = session_failure(&event);
				let _ = to_controller.send(AppMsg::Net(NetMsg::Event {
					connection,
					generation,
					event,
				}));
				if let Some(failure) = failure {
					api.stop_with(failure);
					break;
				}
			}
		})
	};

	// Sequential preview prefetch worker: gentle on REST rate limits, failures silently ignored.
	let (preview_tx, mut preview_rx) = mpsc::channel::<model::Id>(32);
	let previews = {
		let api = api.clone();
		let secret = secret.clone();
		let to_controller = to_controller.clone();
		tokio::spawn(async move {
			while let Some(channel) = preview_rx.recv().await {
				let Some(preview) = fetch_channel_preview(&api, &secret, channel).await else {
					continue;
				};
				if to_controller
					.send(AppMsg::Net(NetMsg::Preview {
						connection,
						channel,
						preview,
					}))
					.is_err()
				{
					break;
				}
			}
		})
	};

	loop {
		tokio::select! {
			failure = api.terminal_failure() => {
				let _ = to_controller.send(AppMsg::Net(NetMsg::Terminal {
					connection,
					generation,
					failure,
					ready: ready.load(Ordering::Relaxed),
					expiry: expiry.get().map(ToString::to_string),
				}));
				break;
			}
			command = commands.recv() => {
				let Some(command) = command else { break; };
				match command {
					SessionCmd::Shutdown => break,
					SessionCmd::Command(command) => {
						let api = api.clone();
						let to_controller = to_controller.clone();
						tokio::spawn(async move {
							let event = api.execute(command).await;
							let failure = session_failure(&event);
							let _ = to_controller.send(AppMsg::Net(NetMsg::Event { connection, generation, event }));
							if let Some(failure) = failure {
								api.stop_with(failure);
							}
						});
					}
					SessionCmd::Write(command) => {
						match write_tx.try_send(command) {
							Ok(()) => {}
							Err(mpsc::error::TrySendError::Full(command)) => {
								let event = match command {
									Command::Send { nonce, .. } | Command::VerifiedSend { nonce, .. } | Command::Forward { nonce, .. } => Event::SendResult {
										nonce,
										result: Err(client_core::SENDING_TOO_FAST),
									},
									command => Event::Rejected(Box::new(command)),
								};
								let _ = to_controller.send(AppMsg::Net(NetMsg::Event { connection, generation, event }));
							}
							Err(mpsc::error::TrySendError::Closed(_)) => {}
						}
					}
					SessionCmd::PrefetchPreview { channel } => {
						let _ = preview_tx.try_send(channel);
					}
					SessionCmd::RingCall { channel, request, stop, recipient } => {
						let api = api.clone();
						let to_controller = to_controller.clone();
						tokio::spawn(async move {
							if let Err(failure) = api.ring_call(channel, recipient, stop).await {
								let label = failure.label();
								let _ = to_controller.send(AppMsg::Net(NetMsg::Event {
									connection,
									generation,
									event: Event::Voice(client_core::voice::Event::RingFailed { channel, request, message: label }),
								}));
								if failure.ends_session() {
									api.stop_with(failure);
								}
							}
						});
					}
					SessionCmd::Upload { command, sources } => {
						let api = api.clone();
						let to_controller = to_controller.clone();
						tokio::spawn(async move {
							let (progress_tx, _progress_rx) = watch::channel(discord_api::upload::Status::Preparing);
							let (cancel_tx, cancel_rx) = watch::channel(false);
							let event = api
								.upload_messages(command, sources, progress_tx, cancel_rx, None)
								.await;
							// Keep the cancel sender alive until the upload task finishes.
							drop(cancel_tx);
							let failure = session_failure(&event);
							let _ = to_controller.send(AppMsg::Net(NetMsg::Event {
								connection,
								generation,
								event,
							}));
							if let Some(failure) = failure {
								api.stop_with(failure);
							}
						});
					}
					SessionCmd::Voice(control) => {
						let (channel, request) = voice_control_owner(&control);
						if let Err(error) = voice_tx.try_send(control) {
							let control = match error {
								mpsc::error::TrySendError::Full(control) | mpsc::error::TrySendError::Closed(control) => control,
							};
							if let client_core::voice::Command::Leave { channel, request } = control {
								// A dropped leave means the local call is gone; the gateway ends with the session.
								let _ = to_controller.send(AppMsg::Net(NetMsg::Event {
									connection,
									generation,
									event: Event::Voice(client_core::voice::Event::Departed { channel, request }),
								}));
							} else {
								let _ = to_controller.send(AppMsg::Net(NetMsg::Event {
									connection,
									generation,
									event: Event::Voice(client_core::voice::Event::Failed {
										channel,
										request,
										message: "Voice signaling is busy; try again",
									}),
								}));
							}
						}
					}
				}
			}
		}
	}
	gateway.abort();
	writer.abort();
	previews.abort();
}

/// Fetch the latest message of one channel over the authenticated REST route and turn it into a
/// DM-row preview. One attempt, bounded response size, every failure returns `None`.
async fn fetch_channel_preview(
	api: &DiscordApi,
	secret: &SessionSecret,
	channel: model::Id,
) -> Option<crate::viewmodel::Preview> {
	use std::time::Duration;
	use wreq::header::{AUTHORIZATION, HeaderValue, USER_AGENT};
	const MAX_PREVIEW_BYTES: usize = 256 * 1024;
	if channel.0 == 0 {
		return None;
	}
	let client = tokio::time::timeout(Duration::from_secs(10), api.rest_client())
		.await
		.ok()?
		.ok()?;
	let url = format!(
		"{}/channels/{}/messages?limit=1",
		discord_api::api_base(),
		channel.0
	);
	let mut request = client
		.get(&url)
		.header(USER_AGENT, client_core::fingerprint::user_agent());
	let mut authorization = HeaderValue::from_str(secret.expose()).ok()?;
	authorization.set_sensitive(true);
	request = request.header(AUTHORIZATION, authorization);
	if let Ok(properties) = HeaderValue::from_str(&client_core::fingerprint::super_properties()) {
		request = request.header("x-super-properties", properties);
	}
	let request = client_core::fingerprint::discord_request(request, &url);
	let response = tokio::time::timeout(Duration::from_secs(15), request.send())
		.await
		.ok()?
		.ok()?;
	if !response.status().is_success()
		|| response
			.content_length()
			.is_some_and(|length| length > MAX_PREVIEW_BYTES as u64)
	{
		return None;
	}
	let bytes = tokio::time::timeout(Duration::from_secs(15), response.bytes())
		.await
		.ok()?
		.ok()?;
	if bytes.len() > MAX_PREVIEW_BYTES {
		return None;
	}
	let body: serde_json::Value = serde_json::from_slice(&bytes).ok()?;
	let first = body.as_array()?.first()?;
	crate::viewmodel::preview_from_rest(first)
}
