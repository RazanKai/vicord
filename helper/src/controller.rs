//! Bridge controller: owns `client_core::State` on its own thread, translates mod commands into
//! Serein/Discord actions and projects state changes into protocol events on stdout.
use crate::{
	app::{AppMsg, NetMsg, VoiceNotice},
	images::Registry,
	net::{NetHandle, spawn_session},
	protocol::{self, Output},
	session::{LoginManager, LoginReport},
	store,
	viewmodel::{self, Previews},
	voice::{self, LocalCall},
	voice_rt::VoiceRtCmd,
};
use client_core::{
	Command as CoreCommand, Envelope, Event, State,
	auth::{AuthState, Failure, SessionSecret},
	voice::{Phase, Secret},
};
use model::{Id, Message};
use serde_json::{Value, json};
use std::{
	collections::{HashMap, HashSet},
	path::PathBuf,
	sync::Arc,
	time::{Duration, Instant},
};

#[derive(Clone, Debug, PartialEq, Eq)]
enum View {
	Dms,
	Friends,
	Guild(Id),
	Channel(Id),
	/// Phone app is closed (or not yet opened): no conversation is open on screen.
	Closed,
}

/// True when the phone app is open on this exact conversation.
fn is_open_channel_view(view: &View, channel: Id) -> bool {
	matches!(view, View::Channel(id) if *id == channel)
}

/// Conversation whose notifications are suppressed right now (only an open channel view).
fn suppressed_conversation(view: &View) -> Option<Id> {
	match view {
		View::Channel(id) => Some(*id),
		_ => None,
	}
}

/// Auto mark-read only applies when the user is actually looking at that conversation.
fn should_auto_mark_read(view: &View, selected: Option<Id>, channel: Id) -> bool {
	is_open_channel_view(view, channel) && selected == Some(channel)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ConnState {
	SignedOut,
	Connecting,
	Online,
	Offline,
	AuthRequired,
}

impl ConnState {
	fn as_str(self) -> &'static str {
		match self {
			Self::SignedOut => "signed_out",
			Self::Connecting => "connecting",
			Self::Online => "online",
			Self::Offline => "offline",
			Self::AuthRequired => "auth_required",
		}
	}
}

const AUTH_REASON: &str = "Session expired. Sign in again.";
const RECONNECT_MIN: Duration = Duration::from_secs(1);
const RECONNECT_MAX: Duration = Duration::from_secs(30);
const VOICE_JOIN_TIMEOUT: Duration = Duration::from_secs(30);
/// Bounded wait on shutdown for a voice leave to be written to the gateway before teardown.
const SHUTDOWN_LEAVE_WAIT: Duration = Duration::from_millis(350);

pub struct Controller {
	output: Output,
	sender: std::sync::mpsc::Sender<AppMsg>,
	state: State,
	data_dir: PathBuf,
	runtime: tokio::runtime::Handle,
	login: LoginManager,
	voice_rt: tokio::sync::mpsc::UnboundedSender<VoiceRtCmd>,
	images: Registry,
	previews: Previews,
	prefetch_requested: HashSet<Id>,
	known_names: HashMap<Id, String>,
	view: View,
	conn: ConnState,
	reason: String,
	secret: Option<Arc<SessionSecret>>,
	candidate: Option<Arc<SessionSecret>>,
	candidate_started: Option<Instant>,
	net: Option<NetHandle>,
	next_connection: u64,
	active_connection: Option<u64>,
	ready_seen: bool,
	reconnect_at: Option<Instant>,
	reconnect_backoff: Duration,
	last_total_unread: u32,
	last_status: Option<Value>,
	last_call: Option<Value>,
	local_call: Option<LocalCall>,
	call_started: Option<(u64, u64)>,
	queued_start: Option<(Id, bool)>,
	awaiting_departure: Option<(Id, u64)>,
	muted_pref: bool,
	last_incoming: Option<Id>,
	history_anchor: Option<Id>,
	typing_last: Vec<String>,
}

impl Controller {
	#[allow(clippy::too_many_arguments)]
	pub fn new(
		output: Output,
		sender: std::sync::mpsc::Sender<AppMsg>,
		data_dir: PathBuf,
		runtime: tokio::runtime::Handle,
		login: LoginManager,
		voice_rt: tokio::sync::mpsc::UnboundedSender<VoiceRtCmd>,
		images: Registry,
	) -> Self {
		Self {
			output,
			sender,
			state: State::default(),
			data_dir,
			runtime,
			login,
			voice_rt,
			images,
			previews: Previews::new(),
			prefetch_requested: HashSet::new(),
			known_names: HashMap::new(),
			view: View::Dms,
			conn: ConnState::SignedOut,
			reason: String::new(),
			secret: None,
			candidate: None,
			candidate_started: None,
			net: None,
			next_connection: 1,
			active_connection: None,
			ready_seen: false,
			reconnect_at: None,
			reconnect_backoff: RECONNECT_MIN,
			last_total_unread: 0,
			last_status: None,
			last_call: None,
			local_call: None,
			call_started: None,
			queued_start: None,
			awaiting_departure: None,
			muted_pref: false,
			last_incoming: None,
			history_anchor: None,
			typing_last: Vec::new(),
		}
	}

	/// Send the handshake reply, initial status/login/call and start a saved session.
	pub fn run(mut self, rx: std::sync::mpsc::Receiver<AppMsg>) {
		self.output.send_json(&protocol::hello_ok());
		self.startup();
		loop {
			match rx.recv_timeout(Duration::from_millis(200)) {
				Ok(AppMsg::StdinClosed) => break,
				Ok(msg) => self.handle(msg),
				Err(std::sync::mpsc::RecvTimeoutError::Timeout) => self.tick(),
				Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => break,
			}
		}
		self.shutdown();
	}

	fn startup(&mut self) {
		let saved = store::load_account(&self.data_dir);
		let mut logged_out = true;
		if let Some(token) = saved {
			match SessionSecret::from_owner_input(token) {
				Ok(secret) => {
					logged_out = false;
					let secret = Arc::new(secret);
					self.secret = Some(secret.clone());
					self.set_status(ConnState::Connecting, "Connecting to Discord…");
					self.start_connection(secret);
				}
				Err(_) => {
					let _ = store::delete_account(&self.data_dir);
				}
			}
		}
		if logged_out {
			self.conn = ConnState::SignedOut;
			self.reason.clear();
			self.emit_status(true);
			self.emit_login(LoginReport {
				state: "idle",
				url: String::new(),
				message: String::new(),
			});
		}
		self.emit_call_if_changed(true);
		self.emit_unread_if_changed(true);
	}

	fn shutdown(&mut self) {
		// Leave an active call gracefully and give the gateway a short bounded window to flush
		// the voice leave before the runtime is torn down. Total exit stays well under 2 s.
		let in_call = self.state.voice.active.is_some() || self.local_call.is_some();
		if in_call {
			self.stop_local_voice_leave();
			if self.net.is_some() {
				std::thread::sleep(SHUTDOWN_LEAVE_WAIT);
			}
		}
		if let Some(handle) = self.net.take() {
			handle.shutdown();
		}
		let _ = self.voice_rt.send(VoiceRtCmd::Shutdown);
		self.login.shutdown();
	}

	fn handle(&mut self, msg: AppMsg) {
		match msg {
			AppMsg::Mod(value) => self.handle_command(value),
			AppMsg::Net(msg) => self.handle_net(msg),
			AppMsg::Login(report) => self.emit_login(report),
			AppMsg::TokenCandidate { secret } => self.handle_token_candidate(secret),
			AppMsg::Image(result) => {
				if let Some((id, width, height, rgba)) = self.images.store(result) {
					self.output.send_image(id, width, height, &rgba);
				}
			}
			AppMsg::Voice(notice) => self.handle_voice_notice(notice),
			AppMsg::StdinClosed => {}
		}
	}

	// ───────────────────────── output helpers ─────────────────────────

	fn emit_status(&mut self, force: bool) {
		let mut value = json!({
			"t": "status",
			"state": self.conn.as_str(),
			"reason": self.reason,
		});
		if self.conn == ConnState::Online
			&& let Some(account) = viewmodel::account_json(&self.state, &self.images)
		{
			value["account"] = account;
		}
		if force || self.last_status.as_ref() != Some(&value) {
			self.last_status = Some(value.clone());
			self.output.send_json(&value);
		}
	}

	fn set_status(&mut self, state: ConnState, reason: &str) {
		self.conn = state;
		self.reason = reason.to_owned();
		self.emit_status(false);
	}

	fn emit_login(&self, report: LoginReport) {
		self.output.send_json(&json!({
			"t": "login",
			"state": report.state,
			"url": report.url,
			"message": report.message,
		}));
	}

	fn emit_error(&self, message: impl Into<String>) {
		let message: String = message.into().chars().take(300).collect();
		self.output.send_json(&json!({"t": "error", "message": message}));
	}

	fn emit_toast(&self, text: &str, duration_ms: u32) {
		let text = viewmodel::truncate_chars(text, viewmodel::TOAST_MAX_CHARS);
		self.output
			.send_json(&json!({"t": "toast", "text": text, "duration_ms": duration_ms}));
	}

	fn send_notify(&self, spec: viewmodel::NotifySpec) {
		self.output.send_json(&json!({
			"t": "notify",
			"kind": spec.kind,
			"title": viewmodel::truncate_chars(&spec.title, viewmodel::TOAST_MAX_CHARS),
			"text": viewmodel::truncate_chars(&spec.text, viewmodel::TOAST_MAX_CHARS),
			"duration_ms": spec.duration_ms,
			"channel": spec.channel.to_string(),
			"avatar": spec.avatar,
		}));
	}

	fn emit_unread_if_changed(&mut self, force: bool) {
		let total = viewmodel::total_unread(&self.state);
		if force || total != self.last_total_unread {
			self.last_total_unread = total;
			self.output.send_json(&json!({"t": "unread", "total": total}));
		}
	}

	fn privacy_code(&self) -> &str {
		self.local_call
			.as_ref()
			.map(|call| call.privacy_code.as_str())
			.unwrap_or("")
	}

	fn current_call_json(&mut self) -> Value {
		let connected = self
			.state
			.voice
			.active
			.as_ref()
			.filter(|call| call.phase != Phase::Failed)
			.and_then(|call| call.connected_at.map(|at| (call.request, at)));
		if let Some((request, at)) = connected {
			if self.call_started.as_ref().is_none_or(|(r, _)| *r != request) {
				let elapsed = at.elapsed().as_millis() as u64;
				self.call_started = Some((request, voice::unix_ms().saturating_sub(elapsed)));
			}
		} else {
			self.call_started = None;
		}
		let started_at = self.call_started.map(|(_, ms)| ms);
		voice::call_json_from(
			&self.state,
			self.privacy_code(),
			self.muted_pref,
			&self.images,
			started_at,
		)
	}

	fn emit_call_if_changed(&mut self, force: bool) {
		let value = self.current_call_json();
		if force || self.last_call.as_ref() != Some(&value) {
			self.last_call = Some(value.clone());
			let mut event = value;
			event["t"] = json!("call");
			self.output.send_json(&event);
			// The server rail's voice_active badge depends on the active call.
			if matches!(self.view, View::Dms) && self.conn == ConnState::Online {
				self.emit_dms_home();
			}
		}
	}

	fn open_conversation(&self) -> Option<Id> {
		suppressed_conversation(&self.view)
	}

	fn is_open_channel(&self, channel: Id) -> bool {
		is_open_channel_view(&self.view, channel)
	}

	fn emit_dms_home(&self) {
		self.output
			.send_json(&viewmodel::dms_home_json(&self.state, &self.images, &self.previews));
	}

	fn emit_friends(&self) {
		self.output
			.send_json(&viewmodel::friends_json(&self.state, &self.images));
	}

	fn emit_guild(&self, id: Id) {
		match viewmodel::guild_json(&self.state, id, &self.images) {
			Some(value) => self.output.send_json(&value),
			None => self.emit_error("That server is not available."),
		}
	}

	fn call_for_channel(&mut self, channel: Id) -> Option<Value> {
		if voice::call_channel(&self.state) == Some(channel) {
			Some(self.current_call_json())
		} else {
			None
		}
	}

	fn emit_channel(&mut self, id: Id) {
		let call = self.call_for_channel(id);
		match viewmodel::channel_json(&self.state, id, &self.images, call) {
			Some(value) => self.output.send_json(&value),
			None => self.emit_error("That conversation is not available."),
		}
	}

	fn emit_current_view(&mut self) {
		match self.view.clone() {
			View::Dms => {
				self.emit_dms_home();
			}
			View::Friends => self.emit_friends(),
			View::Guild(id) => self.emit_guild(id),
			View::Channel(id) => {
				self.emit_channel(id);
				self.auto_mark_read(id);
			}
			// Phone closed: nothing is on screen to refresh.
			View::Closed => {}
		}
	}

	fn emit_typing_if_changed(&mut self) {
		let names = viewmodel::typing_names(&self.state, Instant::now());
		if names != self.typing_last {
			self.typing_last = names.clone();
			if let View::Channel(id) = self.view {
				self.output.send_json(
					&json!({"t": "typing", "channel": id.to_string(), "names": names}),
				);
			}
		}
	}

	// ───────────────────────── connections ─────────────────────────

	fn start_connection(&mut self, secret: Arc<SessionSecret>) {
		if let Some(old) = self.net.take() {
			old.shutdown();
		}
		let connection = self.next_connection;
		self.next_connection = self.next_connection.wrapping_add(1).max(1);
		self.active_connection = Some(connection);
		self.ready_seen = false;
		self.reconnect_at = None;
		let handle = spawn_session(
			&self.runtime,
			connection,
			self.state.generation,
			secret,
			None,
			self.sender.clone(),
		);
		self.net = Some(handle);
	}

	fn stop_net(&mut self) {
		if let Some(handle) = self.net.take() {
			handle.shutdown();
		}
		self.active_connection = None;
		self.ready_seen = false;
	}

	fn handle_net(&mut self, msg: NetMsg) {
		match msg {
			NetMsg::SendThrottled { .. } => {}
			NetMsg::Preview {
				connection,
				channel,
				preview,
			} => {
				if Some(connection) != self.active_connection {
					return;
				}
				if self.previews.apply_prefetch(channel, preview)
					&& matches!(self.view, View::Dms)
				{
					self.emit_dms_home();
				}
			}
			NetMsg::Terminal {
				connection,
				failure,
				ready,
				expiry,
				..
			} => {
				if Some(connection) != self.active_connection {
					return;
				}
				self.active_connection = None;
				self.net = None;
				self.reconnect_at = None;
				self.stop_local_voice_local();
				let _ = self.voice_rt.send(VoiceRtCmd::Stop);
				let _ = expiry;
				let outcome = classify_terminal(self.candidate.is_some(), ready, failure);
				if outcome == TerminalOutcome::CandidateRejected {
					// The token candidate from the login flow was rejected before READY.
					self.candidate = None;
					self.candidate_started = None;
					let message = if matches!(
						failure,
						Failure::Expired | Failure::InvalidCredential | Failure::Forbidden
					) {
						"Discord rejected that login. Check the token and try again.".to_owned()
					} else if failure == Failure::Network {
						"Could not reach Discord. Check your connection and try again.".to_owned()
					} else {
						failure.label().to_owned()
					};
					self.login.candidate_result(false, message.clone());
					if self.secret.is_some() {
						self.reconnect_at = Some(Instant::now() + Duration::from_millis(500));
						self.set_status(ConnState::Connecting, "Reconnecting to Discord…");
					} else {
						self.conn = ConnState::SignedOut;
						self.reason.clear();
						self.emit_status(true);
					}
					self.emit_call_if_changed(false);
					return;
				}
				if outcome == TerminalOutcome::AuthRequired {
					self.secret = None;
					self.candidate = None;
					let _ = store::delete_account(&self.data_dir);
					self.reset_account_state();
					self.set_status(ConnState::AuthRequired, AUTH_REASON);
					self.emit_login(LoginReport {
						state: "idle",
						url: String::new(),
						message: AUTH_REASON.into(),
					});
					self.emit_toast(AUTH_REASON, 6000);
				} else {
					let reason = failure.label().to_owned();
					self.set_status(ConnState::Offline, &reason);
					let delay = self.reconnect_backoff;
					self.reconnect_at = Some(Instant::now() + delay);
					self.reconnect_backoff = next_backoff(delay);
				}
				self.emit_unread_if_changed(false);
				self.emit_call_if_changed(false);
			}
			NetMsg::Event {
				connection,
				generation,
				event,
			} => {
				if !accepts_event(
					self.active_connection,
					connection,
					self.state.generation,
					generation,
				) {
					return;
				}
				if let Event::TokenRefreshed(secret) = &event {
					let token = secret.expose().to_owned();
					if store::save_account(&self.data_dir, &token).is_ok() {
						self.secret = SessionSecret::from_owner_input(token).ok().map(Arc::new);
					}
					return;
				}
				self.handle_event(event);
			}
		}
	}

	fn try_reconnect(&mut self) {
		if self.reconnect_at.is_some_and(|at| Instant::now() >= at) {
			self.reconnect_at = None;
			if let Some(secret) = self.secret.clone() {
				if self.conn != ConnState::Online {
					self.set_status(ConnState::Connecting, "Connecting to Discord…");
				}
				self.start_connection(secret);
			}
		}
	}

	/// Ask the net session for the latest message of up to 25 recent DM/group channels that
	/// have no cached preview yet. Bounded to once per channel per account session; failures
	/// are silently ignored by the worker.
	fn request_missing_previews(&mut self) {
		if self.net.is_none() {
			return;
		}
		let ids = viewmodel::channels_needing_preview(
			&self.state,
			&self.previews,
			&self.prefetch_requested,
			25,
		);
		for channel in ids {
			self.prefetch_requested.insert(channel);
			if let Some(net) = &self.net {
				net.prefetch_preview(channel);
			}
		}
	}

	fn reset_account_state(&mut self) {
		self.state.logout();
		self.previews = Previews::new();
		self.prefetch_requested.clear();
		self.known_names.clear();
		self.local_call = None;
		self.call_started = None;
		self.queued_start = None;
		self.awaiting_departure = None;
		self.last_incoming = None;
		self.history_anchor = None;
		self.typing_last.clear();
		self.last_total_unread = 0;
		self.muted_pref = false;
		self.output.send_json(&json!({"t": "unread", "total": 0}));
		let idle = voice::idle_call_json(false);
		self.last_call = Some(idle.clone());
		let mut event = idle;
		event["t"] = json!("call");
		self.output.send_json(&event);
	}

	// ───────────────────────── events ─────────────────────────

	fn handle_event(&mut self, event: Event) {
		let ready = event.ready_navigation().is_some();
		let mut incoming_message: Option<Message> = None;
		let mut history: Option<(Id, bool)> = None;
		let mut history_failed: Option<(Id, String)> = None;
		let mut typing_event = false;
		let mut disconnected = false;
		let mut resumed = false;
		let mut read_state = false;
		let mut channels_changed = false;
		let mut folders_changed = false;
		let mut voice_event_seen = false;
		let mut patch_channel: Option<Id> = None;

		match &event {
			Event::Voice(voice_event) => {
				voice_event_seen = true;
				self.observe_voice_event(voice_event);
			}
			Event::GuildFolders(_) => folders_changed = true,
			Event::Message(message) => incoming_message = Some(message.clone()),
			Event::SendResult {
				result: Ok(message), ..
			} => incoming_message = Some(message.clone()),
			Event::History { channel, older, .. } => history = Some((*channel, *older)),
			Event::HistoryFailed {
				channel, failure, ..
			} => history_failed = Some((*channel, failure.label().to_owned())),
			Event::Typing(_) => typing_event = true,
			Event::Disconnected => disconnected = true,
			Event::Resumed => resumed = true,
			Event::ReadState(_) => read_state = true,
			Event::ChannelCreated(_)
			| Event::ChannelRestored(_)
			| Event::ChannelChanged(_)
			| Event::Unavailable(_)
			| Event::ThreadRemoved { .. }
			| Event::ThreadsSync { .. }
			| Event::RecipientAdded { .. }
			| Event::RecipientRemoved { .. }
			| Event::GuildChanged(_)
			| Event::GuildJoined(_) => channels_changed = true,
			Event::Patch(patch) => patch_channel = Some(patch.channel),
			_ => {}
		}

		let generation = self.state.generation;
		self.state.apply(Envelope { generation, event });

		if ready && !self.ready_seen {
			self.on_ready();
		}
		if disconnected && self.conn == ConnState::Online {
			self.set_status(ConnState::Connecting, "Connection lost; reconnecting…");
		}
		if resumed && self.ready_seen && self.conn != ConnState::Online {
			self.set_status(ConnState::Online, "");
		}
		if typing_event {
			self.emit_typing_if_changed();
		}
		if read_state {
			self.emit_unread_if_changed(false);
			match self.view.clone() {
				View::Dms => self.emit_dms_home(),
				View::Guild(id) => self.emit_guild(id),
				_ => {}
			}
		}
		if channels_changed {
			match self.view.clone() {
				View::Dms => self.emit_dms_home(),
				View::Guild(id) => self.emit_guild(id),
				_ => {}
			}
		}
		if folders_changed && matches!(self.view, View::Dms) {
			self.emit_dms_home();
		}

		if let Some(message) = incoming_message {
			self.observe_message(message);
		}
		if let Some((channel, older)) = history
			&& self.is_open_channel(channel)
			&& self.state.selected == Some(channel)
		{
			if older {
				let anchor = self.history_anchor.take();
				let names = self.known_names.clone();
				let messages: Vec<Value> = self
					.state
					.timeline
					.iter()
					.filter(|message| anchor.is_none_or(|anchor| message.id < anchor))
					.map(|message| {
						viewmodel::message_json(&self.state, message, &self.images, &names)
					})
					.collect();
				let has_more = self.state.can_load_older();
				self.output.send_json(&json!({
					"t": "messages_more",
					"channel": channel.to_string(),
					"messages": messages,
					"has_more": has_more,
				}));
			} else {
				self.history_anchor = None;
				if let Some(latest) = self.state.timeline.iter().next_back().cloned() {
					let author = self.state.message_author_name(&latest).to_owned();
					self.previews.observe_named(&self.state, &latest, &author);
				}
				self.emit_channel(channel);
				self.auto_mark_read(channel);
			}
		}
		if let Some((channel, message)) = history_failed
			&& self.is_open_channel(channel)
			&& self.state.selected == Some(channel)
		{
			self.emit_error(message);
			self.emit_channel(channel);
		}
		if let Some(channel) = patch_channel
			&& self.is_open_channel(channel)
			&& self.state.selected == Some(channel)
		{
			self.emit_channel(channel);
		}

		self.after_voice_state();
		self.emit_call_if_changed(false);
		if voice_event_seen && matches!(self.view, View::Dms) && self.conn == ConnState::Online {
			// Server rail voice badges follow roster and call changes while Home is visible.
			self.emit_dms_home();
		}
		self.emit_unread_if_changed(false);
		self.emit_typing_if_changed();
	}

	fn observe_message(&mut self, message: Message) {
		if message.channel.0 == 0 || message.id.0 == 0 {
			return;
		}
		let channel = message.channel;
		let author = self.state.message_author_name(&message).to_owned();
		self.previews.observe_named(&self.state, &message, &author);
		if !author.is_empty() {
			self.known_names.insert(message.author.id, author);
		}
		if let Some(spec) = viewmodel::notify_for_message(
			&self.state,
			&message,
			self.open_conversation(),
			&self.images,
		) {
			self.send_notify(spec);
		}
		// Only a conversation that is actually open on the phone gets live message events and
		// automatic read acknowledgements; a closed app or another view must not mark it read.
		if self.is_open_channel(channel) {
			let current = self
				.state
				.timeline
				.get(message.id)
				.cloned()
				.unwrap_or(message);
			self.output.send_json(&viewmodel::message_event_json(
				&self.state,
				channel,
				&current,
				&self.images,
				&self.known_names,
			));
			self.auto_mark_read(channel);
		}
		match self.view.clone() {
			View::Dms => self.emit_dms_home(),
			View::Guild(id) => self.emit_guild(id),
			_ => {}
		}
	}

	fn on_ready(&mut self) {
		self.ready_seen = true;
		self.reconnect_at = None;
		self.reconnect_backoff = RECONNECT_MIN;
		self.candidate_started = None;
		if let Some(token) = promote_candidate(&mut self.candidate, &mut self.secret) {
			if store::save_account(&self.data_dir, &token).is_err() {
				self.emit_toast("Could not save the login; you may need to sign in again.", 5000);
			}
			self.login.candidate_result(true, "");
		}
		for channel in &self.state.channels {
			for user in &channel.recipients {
				let name = self.state.user_display_name(user).to_owned();
				self.known_names.entry(user.id).or_insert(name);
			}
		}
		if self.state.selected.is_none() {
			self.view = View::Dms;
		}
		self.set_status(ConnState::Online, "");
		self.emit_unread_if_changed(true);
		self.emit_call_if_changed(false);
		self.request_missing_previews();
		// Discord's saved server/folder order arrives as an ordinary read command.
		if let Some(command) = self.state.load_guild_folders()
			&& let Some(net) = &self.net
		{
			net.send_command(command);
		}

		match self.view.clone() {
			View::Dms => self.emit_dms_home(),
			View::Friends => self.emit_friends(),
			View::Guild(id) => {
				if self.state.guild(id).is_some() {
					self.emit_guild(id);
				} else {
					self.view = View::Dms;
					self.emit_dms_home();
				}
			}
			View::Channel(id) => {
				if self.state.channel(id).is_some() {
					if self.state.selected != Some(id)
						&& let Some(command) = self.state.select(id)
						&& let Some(net) = &self.net
					{
						net.send_command(command);
					}
					self.emit_channel(id);
					self.auto_mark_read(id);
				} else {
					self.view = View::Dms;
					self.emit_dms_home();
				}
			}
			// Phone closed while connecting: leave the screen empty until the mod reopens it.
			View::Closed => {}
		}
	}

	fn auto_mark_read(&mut self, channel: Id) {
		if !should_auto_mark_read(&self.view, self.state.selected, channel) {
			return;
		}
		let latest = self.state.timeline.iter().next_back().map(|message| message.id);
		let command = if let Some(latest) = latest {
			self.state.prepare_mark_read(latest)
		} else {
			self.state.prepare_mark_channel_read(channel)
		};
		if let Some(command) = command
			&& let Some(net) = &self.net
		{
			net.send_write(command);
		}
	}

	// ───────────────────────── voice ─────────────────────────

	fn observe_voice_event(&mut self, event: &client_core::voice::Event) {
		use client_core::voice::Event as V;
		let own = self.state.user.as_ref().map(|user| user.id);
		match event {
			V::State {
				request: Some(request),
				channel: Some(channel),
				user,
				session: Some(session),
				negotiation_revision,
				..
			} => {
				if let Some(local) = &mut self.local_call
					&& local.matches(*channel, *request)
					&& Some(*user) == own
				{
					let changed = local
						.session
						.as_ref()
						.is_some_and(|old| old.expose() != session.expose());
					if changed && local.started_media && !local.confirmed {
						local.started_media = false;
						let _ = self.voice_rt.send(VoiceRtCmd::Stop);
					}
					if let Ok(copy) = Secret::new(session.expose().to_owned()) {
						local.session = Some(copy);
					}
					local.negotiation_revision = *negotiation_revision;
				}
			}
			V::Server {
				request,
				channel,
				token,
				endpoint,
				negotiation_revision,
			} => {
				if let Some(local) = &mut self.local_call
					&& local.matches(*channel, *request)
				{
					local.negotiation_revision = *negotiation_revision;
					if let (Some(token), Some(endpoint)) = (
						token.as_ref(),
						endpoint.as_ref().filter(|value| !value.trim().is_empty()),
					) && let Ok(copy) = Secret::new(token.expose().to_owned())
					{
						let changed = local.server.as_ref().is_some_and(|(old_token, old_endpoint)| {
							old_token.expose() != copy.expose() || old_endpoint != endpoint
						});
						if changed && local.started_media && !local.confirmed {
							local.started_media = false;
							let _ = self.voice_rt.send(VoiceRtCmd::Stop);
						}
						local.server = Some((copy, endpoint.clone()));
					}
				}
			}
			V::SessionConfirmed {
				channel,
				request,
				revision,
			} => {
				if let Some(local) = &mut self.local_call
					&& local.matches(*channel, *request)
					&& local.negotiation_revision == Some(*revision)
				{
					local.confirmed = true;
				}
			}
			V::Departed { channel, request } => {
				if departure_matches(self.awaiting_departure, *channel, *request) {
					self.awaiting_departure = None;
					if let Some((next_channel, ring)) = self.queued_start.take() {
						self.begin_call_now(next_channel, ring);
					}
				}
			}
			V::TakenOver { channel, request } => {
				if self
					.local_call
					.as_ref()
					.is_some_and(|local| local.matches(*channel, *request))
				{
					self.local_call = None;
					let _ = self.voice_rt.send(VoiceRtCmd::Stop);
					let _ = self.state.leave_call();
					self.emit_error("This device's call session was replaced.");
				}
			}
			V::Failed {
				channel, request, ..
			} => {
				if self
					.local_call
					.as_ref()
					.is_some_and(|local| local.matches(*channel, *request))
				{
					self.local_call = None;
					let _ = self.voice_rt.send(VoiceRtCmd::Stop);
				}
			}
			V::RingFailed {
				channel, request, ..
			} => {
				if let Some(local) = &mut self.local_call
					&& local.matches(*channel, *request)
				{
					local.ring_sent = false;
				}
			}
			_ => {}
		}
	}

	fn after_voice_state(&mut self) {
		let failed = self
			.state
			.voice
			.active
			.as_ref()
			.filter(|call| call.phase == Phase::Failed)
			.map(|call| call.error.unwrap_or("Voice connection failed").to_owned());
		if let Some(message) = failed {
			self.stop_local_voice_local();
			let _ = self.voice_rt.send(VoiceRtCmd::Stop);
			let _ = self.state.leave_call();
			self.emit_error(message);
		}
		let incoming = self.state.voice.incoming;
		if incoming != self.last_incoming {
			self.last_incoming = incoming;
			if let Some(channel) = incoming
				&& let Some(spec) = viewmodel::incoming_call_notify(&self.state, channel, &self.images)
			{
				self.send_notify(spec);
			}
		}
		self.maybe_start_media();
		self.maybe_mark_connected();
		// Keep the media task's mute gate and channel bitrate in step with call state.
		if let Some(local) = &self.local_call
			&& local.started_media
			&& self.state.voice.active.as_ref().is_some_and(|call| {
				call.request == local.request && call.phase != Phase::Failed
			})
		{
			let muted = self.effective_muted();
			let bitrate = self
				.state
				.channel(local.channel)
				.and_then(|channel| channel.bitrate);
			let _ = self.voice_rt.send(VoiceRtCmd::Controls { muted, bitrate });
		}
	}

	fn maybe_start_media(&mut self) {
		// Copy what the media task needs so no borrow of local_call crosses other `self` uses.
		let Some(local) = &self.local_call else {
			return;
		};
		if local.started_media || !local.has_credentials() || local.negotiation_revision.is_none() {
			return;
		}
		let (channel_id, request) = (local.channel, local.request);
		let session_text = local.session.as_ref().map(|s| s.expose().to_owned());
		let server_text = local
			.server
			.as_ref()
			.map(|(token, endpoint)| (token.expose().to_owned(), endpoint.clone()));
		let active_ok = self.state.voice.active.as_ref().is_some_and(|call| {
			call.channel == channel_id && call.request == request && call.phase != Phase::Failed
		});
		if !active_ok {
			return;
		}
		let (Some(session_text), Some((token_text, endpoint))) = (session_text, server_text) else {
			return;
		};
		let Some(user) = self.state.user.as_ref().map(|user| user.id) else {
			return;
		};
		let Some(channel) = self.state.channel(channel_id) else {
			return;
		};
		let (Ok(session), Ok(token)) = (Secret::new(session_text), Secret::new(token_text)) else {
			return;
		};
		let peer = (channel.guild.is_none() && channel.kind == 1)
			.then(|| channel.recipients.first().map(|user| user.id))
			.flatten();
		let guild = channel.guild;
		let stage = guild.is_some() && peer.is_none() && channel.is_stage();
		let credentials = client_core::voice::VoiceConnection {
			channel: channel_id,
			guild,
			stage,
			user,
			peer,
			session,
			token,
			endpoint,
			request,
		};
		let bitrate = channel.bitrate;
		let muted = self.effective_muted();
		let generation = self.state.generation;
		let connection = self.active_connection.unwrap_or(0);
		if let Some(local) = &mut self.local_call {
			local.started_media = true;
		}
		let _ = self.voice_rt.send(VoiceRtCmd::Start {
			connection,
			generation,
			credentials,
			muted,
			bitrate,
		});
	}

	fn maybe_mark_connected(&mut self) {
		let (channel, request, confirmed, ready, waiting) = match &self.local_call {
			Some(local) => (
				local.channel,
				local.request,
				local.confirmed,
				local.media_ready,
				local.waiting_for_peer,
			),
			None => return,
		};
		if !ready || waiting || !confirmed {
			return;
		}
		let active = self.state.voice.active.as_ref().is_some_and(|call| {
			call.channel == channel && call.request == request && call.phase != Phase::Failed
		});
		if !active {
			return;
		}
		if !matches!(
			self.state.voice.active.as_ref().map(|call| call.phase),
			Some(Phase::Connected | Phase::Waiting | Phase::Failed)
		) {
			self.state
				.apply_voice(client_core::voice::Event::Progress {
					channel,
					request,
					phase: Phase::Connected,
				});
		}
		let should_ring = self
			.local_call
			.as_ref()
			.is_some_and(|local| local.ring && !local.ring_sent);
		if should_ring {
			if let Some(local) = &mut self.local_call {
				local.ring_sent = true;
			}
			if let Some(net) = &self.net {
				net.ring_call(channel, request, false, None);
			}
		}
	}

	fn effective_muted(&self) -> bool {
		self.muted_pref
			|| self.state.voice.active.as_ref().is_some_and(|call| {
				call.muted || call.server_muted || call.deafened || call.server_deafened
			})
	}

	fn stop_local_voice_local(&mut self) {
		self.local_call = None;
		self.call_started = None;
		self.queued_start = None;
		self.awaiting_departure = None;
	}

	fn send_voice_command(&self, command: CoreCommand) {
		if let Some(net) = &self.net {
			match command {
				CoreCommand::Voice(control) => net.send_voice(control),
				other => net.send_command(other),
			}
		}
	}

	fn begin_call_now(&mut self, channel: Id, ring: bool) {
		if self.net.is_none() || self.conn != ConnState::Online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		match self
			.state
			.try_start_call(channel, ring, self.muted_pref, false)
		{
			Ok(command) => {
				let request = match &command {
					CoreCommand::Voice(client_core::voice::Command::Join { request, .. }) => {
						*request
					}
					_ => 0,
				};
				let connection = self.active_connection.unwrap_or(0);
				let generation = self.state.generation;
				self.local_call = Some(LocalCall::new(
					connection, generation, channel, request, ring,
				));
				self.awaiting_departure = None;
				self.send_voice_command(command);
				let _ = self.voice_rt.send(VoiceRtCmd::Stop);
				self.emit_call_if_changed(false);
			}
			Err(message) => self.emit_error(message),
		}
	}

	fn leave_before_new_call(&mut self, channel: Id, ring: bool) -> bool {
		let plan = leave_plan(self.state.voice.active.as_ref().map(|call| {
			(call.channel, call.request, call.phase == Phase::Failed)
		}));
		let Some((old_channel, old_request)) = plan else {
			return false;
		};
		self.stop_ringing_for_local();
		let leave = self.state.leave_call();
		self.local_call = None;
		self.call_started = None;
		let _ = self.voice_rt.send(VoiceRtCmd::Stop);
		if let Some(command) = leave {
			self.send_voice_command(command);
		}
		self.awaiting_departure = Some((old_channel, old_request));
		self.queued_start = Some((channel, ring));
		self.emit_call_if_changed(false);
		true
	}

	fn handle_call_start(&mut self, channel: Id) {
		let Some(channel_info) = self.state.channel(channel) else {
			self.emit_error("That conversation is not available.");
			return;
		};
		if channel_info.guild.is_some() || !matches!(channel_info.kind, 1 | 3) {
			self.emit_error("Calls can only be started in a DM or group DM.");
			return;
		}
		if self.state.voice.incoming == Some(channel) {
			self.handle_call_answer();
			return;
		}
		if self.leave_before_new_call(channel, true) {
			return;
		}
		self.begin_call_now(channel, true);
	}

	fn handle_voice_join(&mut self, guild: Id, channel: Id) {
		let Some(channel_info) = self.state.channel(channel) else {
			self.emit_error("That voice channel is not available.");
			return;
		};
		if channel_info.guild != Some(guild) || !channel_info.is_guild_voice() {
			self.emit_error("That is not a voice channel of this server.");
			return;
		}
		if self.leave_before_new_call(channel, false) {
			return;
		}
		self.begin_call_now(channel, false);
	}

	fn handle_call_answer(&mut self) {
		let Some(channel) = self.state.voice.incoming else {
			self.emit_error("No incoming call to answer.");
			return;
		};
		if self.net.is_none() || self.conn != ConnState::Online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		match self
			.state
			.try_start_call(channel, false, self.muted_pref, false)
		{
			Ok(command) => {
				let request = match &command {
					CoreCommand::Voice(client_core::voice::Command::Join { request, .. }) => {
						*request
					}
					_ => 0,
				};
				let connection = self.active_connection.unwrap_or(0);
				let generation = self.state.generation;
				self.local_call = Some(LocalCall::new(
					connection, generation, channel, request, false,
				));
				self.last_incoming = None;
				self.send_voice_command(command);
				self.emit_call_if_changed(false);
			}
			Err(message) => self.emit_error(message),
		}
	}

	fn handle_call_decline(&mut self) {
		let own = self.state.user.as_ref().map(|user| user.id);
		let Some(incoming) = self.state.voice.incoming else {
			self.emit_error("No incoming call to decline.");
			return;
		};
		if let Some(CoreCommand::Voice(client_core::voice::Command::Decline { channel })) =
			self.state.decline_call()
			&& let Some(user) = own
			&& let Some(net) = &self.net
		{
			net.ring_call(channel, 0, true, Some(user));
		}
		if self.last_incoming == Some(incoming) {
			self.last_incoming = None;
		}
		self.emit_call_if_changed(false);
	}

	fn handle_voice_leave(&mut self) {
		if self.state.voice.active.is_some() || self.local_call.is_some() {
			self.stop_ringing_for_local();
			let leave = self.state.leave_call();
			self.local_call = None;
			self.call_started = None;
			self.queued_start = None;
			self.awaiting_departure = None;
			if let Some(command) = leave {
				self.send_voice_command(command);
			}
			let _ = self.voice_rt.send(VoiceRtCmd::Stop);
			self.emit_call_if_changed(false);
		} else if self.state.voice.incoming.is_some() {
			self.handle_call_decline();
		} else {
			self.emit_call_if_changed(false);
		}
	}

	fn handle_mute(&mut self, muted: bool) {
		self.muted_pref = muted;
		if let Some(call) = self
			.state
			.voice
			.active
			.as_ref()
			.filter(|call| call.phase != Phase::Failed)
		{
			let channel = call.channel;
			let bitrate = self.state.channel(channel).and_then(|channel| channel.bitrate);
			if let Some(command) = self.state.set_call_mute(muted, false) {
				self.send_voice_command(command);
			}
			let control_muted = self.effective_muted();
			let _ = self.voice_rt.send(VoiceRtCmd::Controls {
				muted: control_muted,
				bitrate,
			});
		}
		self.emit_call_if_changed(false);
	}

	fn handle_voice_notice(&mut self, notice: VoiceNotice) {
		let active_connection = self.active_connection.unwrap_or(0);
		let active_generation = self.state.generation;
		match notice {
			VoiceNotice::TransportReady {
				connection,
				generation,
				channel,
				request,
				..
			} => {
				if connection != active_connection || generation != active_generation {
					return;
				}
				if let Some(local) = &self.local_call
					&& local.matches(channel, request)
					&& local.started_media
					&& !local.confirmed
					&& let Some(revision) = local.negotiation_revision
					&& let Some(net) = &self.net
				{
					net.send_voice(client_core::voice::Command::ConfirmSession {
						channel,
						request,
						revision,
					});
				}
			}
			VoiceNotice::Progress {
				connection,
				generation,
				channel,
				request,
				phase,
			} => {
				if connection != active_connection || generation != active_generation {
					return;
				}
				if let Some(local) = &mut self.local_call
					&& local.matches(channel, request)
				{
					local.waiting_for_peer = false;
					local.media_ready = false;
				} else {
					return;
				}
				self.state
					.apply_voice(client_core::voice::Event::Progress {
						channel,
						request,
						phase,
					});
				self.emit_call_if_changed(false);
			}
			VoiceNotice::WaitingForPeer {
				connection,
				generation,
				channel,
				request,
			} => {
				if connection != active_connection || generation != active_generation {
					return;
				}
				if let Some(local) = &mut self.local_call
					&& local.matches(channel, request)
				{
					local.waiting_for_peer = true;
				} else {
					return;
				}
				self.state
					.apply_voice(client_core::voice::Event::Progress {
						channel,
						request,
						phase: Phase::Waiting,
					});
				self.emit_call_if_changed(false);
			}
			VoiceNotice::MediaReady {
				connection,
				generation,
				channel,
				request,
				privacy_code,
			} => {
				if connection != active_connection || generation != active_generation {
					return;
				}
				let stage = self
					.state
					.channel(channel)
					.is_some_and(|channel| channel.is_stage() && channel.guild.is_some());
				if privacy_code.is_none() && !stage {
					self.fail_call(
						channel,
						request,
						"Required DAVE version 1 encryption was not negotiated",
					);
					return;
				}
				if let Some(local) = &mut self.local_call
					&& local.matches(channel, request)
				{
					local.media_ready = true;
					local.waiting_for_peer = false;
					local.privacy_code = privacy_code.unwrap_or_default();
				} else {
					return;
				}
				self.maybe_mark_connected();
				self.emit_call_if_changed(false);
			}
			VoiceNotice::Failed {
				connection,
				generation,
				channel,
				request,
				message,
			} => {
				if connection != active_connection || generation != active_generation {
					return;
				}
				self.fail_call(channel, request, &message);
			}
			VoiceNotice::Speaking { .. } => {}
		}
	}

	fn fail_call(&mut self, channel: Id, request: u64, message: &str) {
		let local_confirmed = self
			.local_call
			.as_ref()
			.filter(|local| local.matches(channel, request))
			.map(|local| local.confirmed);
		let active = self
			.state
			.voice
			.active
			.as_ref()
			.is_some_and(|call| call.channel == channel && call.request == request);
		if local_confirmed.is_none() && !active {
			return;
		}
		let leave = self.state.leave_call();
		self.local_call = None;
		self.call_started = None;
		self.queued_start = None;
		self.awaiting_departure = None;
		let _ = self.voice_rt.send(VoiceRtCmd::Stop);
		if let Some(net) = &self.net {
			match leave {
				Some(CoreCommand::Voice(control)) => {
					if local_confirmed == Some(true) {
						net.send_voice(control);
					} else if let client_core::voice::Command::Leave { channel, request } = control
					{
						net.send_voice(client_core::voice::Command::AbandonSession {
							channel,
							request,
						});
					}
				}
				_ => {
					net.send_voice(client_core::voice::Command::AbandonSession {
						channel,
						request,
					});
				}
			}
		}
		self.emit_error(message);
		self.emit_call_if_changed(false);
	}

	// ───────────────────────── commands ─────────────────────────

	fn handle_command(&mut self, value: Value) {
		let kind = value["t"].as_str().unwrap_or("");
		match kind {
			"hello" => {
				// Handshake was answered at startup; nothing further to send.
			}
			"ping" => self.output.send_json(&json!({"t": "pong"})),
			"open" => self.handle_open(&value),
			"refresh" => {
				self.emit_status(true);
				self.emit_current_view();
				self.emit_call_if_changed(true);
				self.emit_unread_if_changed(true);
				self.request_missing_previews();
			}
			"send" => self.handle_send(&value),
			"mark_read" => self.handle_mark_read(&value),
			"history" => self.handle_history(&value),
			"call_start" => {
				let Some(channel) = parse_id(&value["channel"]) else {
					self.emit_error("call_start needs a channel id.");
					return;
				};
				self.handle_call_start(channel);
			}
			"call_answer" => self.handle_call_answer(),
			"call_decline" => self.handle_call_decline(),
			"call_hangup" | "voice_leave" => self.handle_voice_leave(),
			"voice_join" => {
				let (Some(guild), Some(channel)) =
					(parse_id(&value["guild"]), parse_id(&value["channel"]))
				else {
					self.emit_error("voice_join needs guild and channel ids.");
					return;
				};
				self.handle_voice_join(guild, channel);
			}
			"mute" => self.handle_mute(value["muted"].as_bool().unwrap_or(false)),
			"login_open" => self.login.open(),
			"login_cancel" => self.login.cancel(),
			"token_set" => {
				if let Some(token) = value["token"].as_str() {
					self.login.token(token.to_owned());
				} else {
					self.emit_error("token_set needs a token.");
				}
			}
			"reconnect" => self.handle_reconnect(),
			"sign_out" => self.handle_sign_out(),
			"image_need" => {
				if let Some(id) = value["id"].as_u64().and_then(|id| u32::try_from(id).ok())
					&& let Some((id, width, height, rgba)) = self.images.resend(id)
				{
					self.output.send_image(id, width, height, &rgba);
				}
			}
			"app_closed" => self.handle_app_closed(),
			"demo_incoming" => {
				self.emit_error("demo_incoming is only available with --demo.");
			}
			other => self.emit_error(format!("Unknown command: {other}")),
		}
	}

	/// The phone app closed: no conversation is open on screen any more, so incoming messages
	/// notify (and are not auto-marked read) while other views/closed keep their loaded state.
	fn handle_app_closed(&mut self) {
		self.view = View::Closed;
		self.history_anchor = None;
		self.typing_last.clear();
	}

	fn handle_open(&mut self, value: &Value) {
		let view = value["view"].as_str().unwrap_or("");
		let id = parse_id(&value["id"]);
		match view {
			"dms" => {
				if self.state.selected.is_some() {
					self.state.leave_conversation();
				}
				self.view = View::Dms;
				self.history_anchor = None;
				self.emit_dms_home();
				self.request_missing_previews();
			}
			"friends" => {
				if self.state.selected.is_some() {
					self.state.leave_conversation();
				}
				self.view = View::Friends;
				self.history_anchor = None;
				self.emit_friends();
			}
			"guild" => {
				let Some(id) = id else {
					self.emit_error("open guild needs an id.");
					return;
				};
				if self.state.guild(id).is_none() {
					self.emit_error("That server is not available.");
					return;
				}
				if self.state.selected.is_some() {
					self.state.leave_conversation();
				}
				self.view = View::Guild(id);
				self.history_anchor = None;
				self.emit_guild(id);
			}
			"channel" => {
				let Some(id) = id else {
					self.emit_error("open channel needs an id.");
					return;
				};
				if self.state.channel(id).is_none() {
					self.emit_error("That conversation is not available.");
					return;
				}
				self.view = View::Channel(id);
				self.history_anchor = None;
				self.typing_last.clear();
				if self.state.selected != Some(id)
					&& let Some(command) = self.state.select(id)
					&& let Some(net) = &self.net
				{
					net.send_command(command);
				}
				self.emit_channel(id);
				self.auto_mark_read(id);
			}
			_ => self.emit_error("open needs view: dms, friends, guild or channel."),
		}
	}

	fn handle_send(&mut self, value: &Value) {
		let Some(channel) = parse_id(&value["channel"]) else {
			self.emit_error("send needs a channel id.");
			return;
		};
		let text = value["text"].as_str().unwrap_or("");
		if self.state.selected != Some(channel) {
			self.emit_error("Open the conversation before sending.");
			return;
		}
		if self.net.is_none() || self.conn != ConnState::Online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let trimmed = viewmodel::trim_message_text(text, 2000);
		if trimmed.trim().is_empty() {
			self.emit_error("Message is empty.");
			return;
		}
		match self.state.prepare_text_send(&trimmed) {
			Some(command) => {
				if let Some(net) = &self.net {
					net.send_write(command);
				}
			}
			None => {
				let status = self.state.status;
				self.emit_error(if status.is_empty() {
					"Sending is unavailable right now.".to_owned()
				} else {
					status.to_owned()
				});
			}
		}
	}

	fn handle_mark_read(&mut self, value: &Value) {
		let Some(channel) = parse_id(&value["channel"]) else {
			self.emit_error("mark_read needs a channel id.");
			return;
		};
		let latest = if self.state.selected == Some(channel) {
			self.state.timeline.iter().next_back().map(|message| message.id)
		} else {
			None
		};
		let command = if let Some(latest) = latest {
			self.state.prepare_mark_read(latest)
		} else {
			self.state.prepare_mark_channel_read(channel)
		};
		if let Some(command) = command {
			if let Some(net) = &self.net {
				net.send_write(command);
			}
		} else if self.state.channel(channel).is_none() {
			self.emit_error("That conversation is not available.");
		}
	}

	fn handle_history(&mut self, value: &Value) {
		let Some(channel) = parse_id(&value["channel"]) else {
			self.emit_error("history needs a channel id.");
			return;
		};
		if self.state.selected != Some(channel) {
			self.emit_error("Open the conversation before loading history.");
			return;
		}
		let before = parse_id(&value["before"]);
		let anchor = self.state.timeline.row_ids().next();
		self.history_anchor = anchor;
		let command = if before.is_none() {
			self.state.older_history()
		} else if self.state.can_load_older() {
			Some(self.state.history(before))
		} else {
			None
		};
		match command {
			Some(command) => {
				if let Some(net) = &self.net {
					net.send_command(command);
				}
			}
			None => {
				self.history_anchor = None;
				self.output.send_json(&json!({
					"t": "messages_more",
					"channel": channel.to_string(),
					"messages": [],
					"has_more": false,
				}));
			}
		}
	}

	fn handle_reconnect(&mut self) {
		let Some(secret) = self.secret.clone() else {
			self.emit_error("Not signed in.");
			self.conn = ConnState::SignedOut;
			self.reason.clear();
			self.emit_status(true);
			return;
		};
		self.stop_local_voice_leave();
		self.stop_net();
		self.reconnect_at = None;
		self.reconnect_backoff = RECONNECT_MIN;
		self.set_status(ConnState::Connecting, "Reconnecting…");
		self.start_connection(secret);
	}

	/// Stop an outgoing DM/group ring once when leaving before the peer answers.
	fn stop_ringing_for_local(&mut self) {
		if let Some(local) = &self.local_call
			&& local.ring
			&& local.ring_sent
			&& let Some(net) = &self.net
		{
			let channel = local.channel;
			let request = local.request;
			net.ring_call(channel, request, true, None);
		}
	}

	fn stop_local_voice_leave(&mut self) {
		self.stop_ringing_for_local();
		let leave = self.state.leave_call();
		self.local_call = None;
		self.call_started = None;
		self.queued_start = None;
		self.awaiting_departure = None;
		if let Some(CoreCommand::Voice(control)) = leave
			&& let Some(net) = &self.net
		{
			net.send_voice(control);
		}
		let _ = self.voice_rt.send(VoiceRtCmd::Stop);
		self.emit_call_if_changed(false);
	}

	fn handle_sign_out(&mut self) {
		self.login.cancel();
		self.stop_local_voice_leave();
		self.stop_net();
		let _ = self.voice_rt.send(VoiceRtCmd::Stop);
		let _ = store::delete_account(&self.data_dir);
		self.secret = None;
		self.candidate = None;
		self.candidate_started = None;
		self.reconnect_at = None;
		self.reset_account_state();
		self.view = View::Dms;
		self.conn = ConnState::SignedOut;
		self.reason.clear();
		self.emit_status(true);
		self.emit_login(LoginReport {
			state: "idle",
			url: String::new(),
			message: String::new(),
		});
		self.emit_call_if_changed(true);
		self.emit_unread_if_changed(true);
		self.emit_dms_home();
	}

	fn handle_token_candidate(&mut self, secret: Arc<SessionSecret>) {
		if self.conn == ConnState::Online || self.state.auth == AuthState::Authenticated {
			self.stop_local_voice_local();
			let _ = self.voice_rt.send(VoiceRtCmd::Stop);
			self.stop_net();
			self.reset_account_state();
		}
		if self.state.user.is_none() {
			self.prefetch_requested.clear();
		}
		self.candidate = Some(secret.clone());
		self.candidate_started = Some(Instant::now());
		self.reconnect_at = None;
		self.set_status(ConnState::Connecting, "Checking your login…");
		self.start_connection(secret);
	}

	// ───────────────────────── periodic ─────────────────────────

	fn tick(&mut self) {
		self.try_reconnect();
		if self.candidate.is_some()
			&& self
				.candidate_started
				.is_some_and(|at| at.elapsed() >= Duration::from_secs(30))
		{
			self.candidate = None;
			self.candidate_started = None;
			let message = "Discord did not answer the login in time. Try again.";
			self.login.candidate_result(false, message);
			self.stop_net();
			if self.secret.is_some() {
				self.reconnect_at = Some(Instant::now());
				self.set_status(ConnState::Offline, message);
			} else {
				self.conn = ConnState::SignedOut;
				self.reason.clear();
				self.emit_status(true);
			}
		}
		let timed_out = self.local_call.as_ref().and_then(|local| {
			(!local.started_media && local.started.elapsed() >= VOICE_JOIN_TIMEOUT)
				.then_some((local.channel, local.request))
		});
		if let Some((channel, request)) = timed_out {
			self.fail_call(
				channel,
				request,
				"Discord did not answer the voice join within 30 seconds; try again.",
			);
		}
		self.emit_typing_if_changed();
		self.emit_call_if_changed(false);
	}
}

fn auth_failure(failure: Failure) -> bool {
	matches!(
		failure,
		Failure::Expired
			| Failure::InvalidCredential
			| Failure::AccountRestricted
			| Failure::ServiceBlocked
			| Failure::Challenged
	)
}

/// Outcome of a session ending, used to decide login candidate rejection, forced sign-in or retry.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum TerminalOutcome {
	CandidateRejected,
	AuthRequired,
	Retry,
}

fn classify_terminal(candidate_present: bool, ready: bool, failure: Failure) -> TerminalOutcome {
	if candidate_present && !ready {
		return TerminalOutcome::CandidateRejected;
	}
	if auth_failure(failure) {
		return TerminalOutcome::AuthRequired;
	}
	TerminalOutcome::Retry
}

/// Next reconnect delay in the bounded exponential backoff schedule (1 s → 30 s).
fn next_backoff(current: Duration) -> Duration {
	(current * 2).min(RECONNECT_MAX)
}

/// Whether an event belongs to the active connection and current account generation.
fn accepts_event(
	active_connection: Option<u64>,
	connection: u64,
	state_generation: u64,
	generation: u64,
) -> bool {
	active_connection == Some(connection) && state_generation == generation
}

/// On READY a pending login candidate becomes the session secret; the returned token is what
/// the caller persists. Returns `None` when no login candidate is pending.
fn promote_candidate(
	candidate: &mut Option<Arc<SessionSecret>>,
	secret: &mut Option<Arc<SessionSecret>>,
) -> Option<String> {
	let candidate = candidate.take()?;
	let token = candidate.expose().to_owned();
	*secret = Some(candidate);
	Some(token)
}

/// One-connection rule: when a call is active (and not failed) a new call must leave it first
/// and wait for Discord's departure acknowledgement before joining. `(channel, request, failed)`.
fn leave_plan(active: Option<(Id, u64, bool)>) -> Option<(Id, u64)> {
	active
		.filter(|(_, _, failed)| !*failed)
		.map(|(channel, request, _)| (channel, request))
}

/// Whether a voice `Departed` event matches the departure a queued call start is waiting on.
fn departure_matches(awaiting: Option<(Id, u64)>, channel: Id, request: u64) -> bool {
	awaiting == Some((channel, request))
}

pub fn parse_id(value: &Value) -> Option<Id> {
	match value {
		Value::String(text) => text.parse().ok(),
		Value::Number(number) => number.as_u64().filter(|id| *id != 0).map(Id),
		_ => None,
	}
}

#[cfg(test)]
mod tests {
	use super::*;
	use crate::protocol::{KIND_JSON, Output};
	use client_core::auth::SessionSecret;
	use std::sync::Arc;

	fn drain_json(rx: &std::sync::mpsc::Receiver<(u8, Vec<u8>)>) -> Vec<Value> {
		let mut values = Vec::new();
		while let Ok((kind, payload)) = rx.try_recv() {
			if kind == KIND_JSON {
				values.push(serde_json::from_slice(&payload).unwrap());
			}
		}
		values
	}

	fn test_controller() -> (
		Controller,
		std::sync::mpsc::Receiver<(u8, Vec<u8>)>,
		tokio::runtime::Runtime,
	) {
		let (output, rx) = Output::sink();
		let (tx, _controller_rx) = std::sync::mpsc::channel::<AppMsg>();
		let runtime = tokio::runtime::Builder::new_current_thread()
			.enable_all()
			.build()
			.unwrap();
		let handle = runtime.handle().clone();
		let login = crate::session::spawn(&handle, tx.clone(), false);
		let (voice_rt, _voice_rx) = tokio::sync::mpsc::unbounded_channel();
		let (image_jobs, _image_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(image_jobs);
		let controller = Controller::new(
			output,
			tx,
			PathBuf::from("/nonexistent-vicord-controller-test"),
			handle,
			login,
			voice_rt,
			images,
		);
		(controller, rx, runtime)
	}

	fn mention_from_other(state: &State) -> Message {
		let own = state.user.as_ref().unwrap();
		let mut message = test_support::message(501, Id(20));
		message.content = "hey @you look at this".into();
		message.mentions = vec![model::User {
			id: own.id,
			name: own.name.clone(),
			..message.author.clone()
		}];
		message
	}

	#[test]
	fn notification_and_mark_read_policy_follows_open_channel_only() {
		let (jobs, _job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let state = test_support::demo_state();
		let dm = test_support::message(501, Id(22));
		let mention = mention_from_other(&state);
		let ordinary = test_support::message(503, Id(20));

		// Open conversation with the same id: suppressed + auto mark-read.
		let open = View::Channel(Id(22));
		assert_eq!(suppressed_conversation(&open), Some(Id(22)));
		assert!(should_auto_mark_read(&open, Some(Id(22)), Id(22)));
		assert!(should_auto_mark_read(&open, Some(Id(99)), Id(22)) == false);
		assert!(
			viewmodel::notify_for_message(&state, &dm, suppressed_conversation(&open), &images).is_none()
		);
		assert!(
			viewmodel::notify_for_message(&state, &mention, suppressed_conversation(&open), &images).is_some()
		);

		// App closed (phone away): same channel id is no longer open → notify, no mark-read.
		let closed = View::Closed;
		assert_eq!(closed, View::Closed);
		assert_eq!(suppressed_conversation(&closed), None);
		assert!(!should_auto_mark_read(&closed, Some(Id(22)), Id(22)));
		let spec = viewmodel::notify_for_message(&state, &dm, suppressed_conversation(&closed), &images)
			.expect("closed app must notify for DMs");
		assert_eq!(spec.kind, "dm");
		let spec =
			viewmodel::notify_for_message(&state, &mention, suppressed_conversation(&closed), &images)
				.expect("closed app must notify for mentions");
		assert_eq!(spec.kind, "mention");
		assert!(
			viewmodel::notify_for_message(&state, &ordinary, suppressed_conversation(&closed), &images)
				.is_none(),
			"ordinary server messages never notify"
		);

		// Other views (dms, friends, guild) and a different open channel: notify, no mark-read.
		let open_other = View::Channel(Id(20));
		assert!(should_auto_mark_read(&open_other, Some(22).map(Id), Id(22)) == false);
		assert!(
			viewmodel::notify_for_message(&state, &dm, suppressed_conversation(&open_other), &images).is_some()
		);
		for view in [View::Dms, View::Friends, View::Guild(Id(10))] {
			assert_eq!(suppressed_conversation(&view), None);
			assert!(!should_auto_mark_read(&view, Some(Id(22)), Id(22)));
			let spec = viewmodel::notify_for_message(&state, &dm, suppressed_conversation(&view), &images)
				.expect("dm must notify outside the open conversation");
			assert_eq!(spec.kind, "dm");
		}
		// Mention while viewing that exact server channel is suppressed; another channel notifies.
		let open_general = View::Channel(Id(20));
		assert!(
			viewmodel::notify_for_message(&state, &mention, suppressed_conversation(&open_general), &images)
				.is_none()
		);
		assert!(
			viewmodel::notify_for_message(&state, &mention, suppressed_conversation(&open), &images).is_some()
		);
	}

	#[test]
	fn controller_app_closed_notifies_and_does_not_emit_messages_or_mark_read() {
		let (mut controller, rx, _runtime) = test_controller();
		controller.state = test_support::demo_state();
		controller.conn = ConnState::Online;
		controller.active_connection = Some(7);
		controller.view = View::Channel(Id(22));
		controller.state.selected = Some(Id(22));
		let generation = controller.state.generation;
		let send_message = |controller: &mut Controller, id: u64| {
			let message = test_support::message(id, Id(22));
			controller.handle(AppMsg::Net(NetMsg::Event {
				connection: 7,
				generation,
				event: Event::Message(message),
			}));
		};

		// Phone closed: incoming DM notifies + unread, never a `message` event (not on screen).
		controller.handle(AppMsg::Mod(json!({"t": "app_closed"})));
		assert_eq!(controller.view, View::Closed);
		let _ = drain_json(&rx);
		send_message(&mut controller, 2001);
		let events = drain_json(&rx);
		assert!(
			events.iter().any(|event| event["t"] == "notify" && event["kind"] == "dm"),
			"closed app must notify: {events:?}"
		);
		assert!(events.iter().any(|event| event["t"] == "unread"));
		assert!(!events.iter().any(|event| event["t"] == "message"));

		// Reopen on the same channel: live message event, no notify (suppressed while open).
		controller.state.selected = Some(Id(22));
		controller.handle(AppMsg::Mod(json!({"t": "open", "view": "channel", "id": "22"})));
		let snapshot = drain_json(&rx);
		assert!(snapshot.iter().any(|event| event["t"] == "channel"));
		send_message(&mut controller, 2003);
		let events = drain_json(&rx);
		assert!(events.iter().any(|event| event["t"] == "message"));
		assert!(!events.iter().any(|event| event["t"] == "notify"));

		// On the Messages list: notify again and refresh dms_home.
		controller.handle(AppMsg::Mod(json!({"t": "open", "view": "dms"})));
		let _ = drain_json(&rx);
		send_message(&mut controller, 2005);
		let events = drain_json(&rx);
		assert!(events.iter().any(|event| event["t"] == "notify" && event["kind"] == "dm"));
		assert!(events.iter().any(|event| event["t"] == "dms_home"));
		assert!(!events.iter().any(|event| event["t"] == "message"));
	}

	#[test]
	fn backoff_schedule_and_auth_failure_classification() {
		let mut delay = RECONNECT_MIN;
		let mut schedule = Vec::new();
		for _ in 0..6 {
			schedule.push(delay.as_secs());
			delay = next_backoff(delay);
		}
		assert_eq!(schedule, vec![1, 2, 4, 8, 16, 30]);
		assert_eq!(next_backoff(RECONNECT_MAX), RECONNECT_MAX);

		// REST 401 and Gateway close 4004 both surface as Failure::Expired from Serein.
		for failure in [
			Failure::Expired,
			Failure::InvalidCredential,
			Failure::AccountRestricted,
			Failure::ServiceBlocked,
			Failure::Challenged,
		] {
			assert!(auth_failure(failure), "{failure:?} must force sign-in");
			assert_eq!(
				classify_terminal(false, true, failure),
				TerminalOutcome::AuthRequired
			);
		}
		for failure in [
			Failure::Network,
			Failure::Protocol,
			Failure::RateLimited,
			Failure::Forbidden,
			Failure::Ambiguous,
			Failure::Capacity,
			Failure::ProtocolAt("stage"),
		] {
			assert!(!auth_failure(failure), "{failure:?} must retry, not sign out");
			assert_eq!(
				classify_terminal(false, true, failure),
				TerminalOutcome::Retry
			);
		}
	}

	#[test]
	fn terminal_outcome_and_generation_filtering() {
		// Login candidate failing before READY is a candidate rejection, not a sign-out.
		assert_eq!(
			classify_terminal(true, false, Failure::Network),
			TerminalOutcome::CandidateRejected
		);
		assert_eq!(
			classify_terminal(true, false, Failure::Expired),
			TerminalOutcome::CandidateRejected
		);
		// A candidate that already reached READY is a normal session.
		assert_eq!(
			classify_terminal(true, true, Failure::Expired),
			TerminalOutcome::AuthRequired
		);
		// Connection and account-generation filters reject stale events.
		assert!(accepts_event(Some(3), 3, 5, 5));
		assert!(!accepts_event(Some(4), 3, 5, 5));
		assert!(!accepts_event(None, 3, 5, 5));
		assert!(!accepts_event(Some(3), 3, 5, 6));
	}

	#[test]
	fn login_token_is_promoted_and_saved_only_after_ready() {
		let dir = tempfile::tempdir().unwrap();
		let candidate = Arc::new(
			SessionSecret::from_owner_input("SYNTHETIC.LOGIN.CANDIDATE.TOKEN".into()).unwrap(),
		);
		let mut pending = Some(candidate.clone());
		let mut secret: Option<Arc<SessionSecret>> = None;

		// Before READY a rejected candidate never reaches promote_candidate and writes nothing.
		assert_eq!(
			classify_terminal(pending.is_some(), false, Failure::Network),
			TerminalOutcome::CandidateRejected
		);
		assert!(store::load_account(dir.path()).is_none());

		// On READY the candidate becomes the session secret and its token is persisted.
		let token = promote_candidate(&mut pending, &mut secret).unwrap();
		assert!(pending.is_none());
		assert!(secret.as_ref().is_some_and(|current| Arc::ptr_eq(current, &candidate)));
		assert!(store::save_account(dir.path(), &token).is_ok());
		assert_eq!(store::load_account(dir.path()).as_deref(), Some(token.as_str()));
		// Promotion happens once; a second READY does not rewrite the token.
		assert!(promote_candidate(&mut pending, &mut secret).is_none());
		// A restored saved token validates as a session secret (used at startup).
		let restored = store::load_account(dir.path()).unwrap();
		assert!(SessionSecret::from_owner_input(restored).is_ok());

		// After READY, expiry forces sign-in (the controller deletes the saved token).
		assert_eq!(
			classify_terminal(false, true, Failure::Expired),
			TerminalOutcome::AuthRequired
		);
	}

	#[test]
	fn ready_loads_guild_folders_and_event_reorders_server_rail() {
		let (mut controller, rx, _runtime) = test_controller();
		let mut state = test_support::demo_state();
		state.demo = false;
		state.auth = AuthState::Authenticated;
		state.gateway_connected = true;
		let template = state.guilds[0].clone();
		for (id, name) in [(11u64, "Alpha"), (12, "Beta")] {
			let mut guild = template.clone();
			guild.id = Id(id);
			guild.name = name.into();
			guild.icon = None;
			state.guilds.push(guild);
		}
		state.invalidate_navigation();
		// READY wiring: load_guild_folders yields the read command and marks it pending.
		let command = state.load_guild_folders();
		assert!(matches!(command, Some(CoreCommand::GuildFolders(None))));
		assert!(state.folders_pending);
		controller.state = state;
		controller.conn = ConnState::Online;
		controller.active_connection = Some(4);
		controller.view = View::Dms;
		let _ = drain_json(&rx);
		let settings = model::guild_folders::Settings {
			folders: vec![model::guild_folders::Folder {
				id: Some(1),
				guild_ids: vec![Id(12), Id(11)],
				name: None,
				color: None,
			}],
			version: 1,
		};
		let generation = controller.state.generation;
		controller.handle(AppMsg::Net(NetMsg::Event {
			connection: 4,
			generation,
			event: Event::GuildFolders(Ok(settings)),
		}));
		assert!(controller.state.guild_folders.is_some());
		let events = drain_json(&rx);
		let home = events
			.iter()
			.rev()
			.find(|event| event["t"] == "dms_home")
			.expect("GuildFolders event must re-emit dms_home on Home");
		let ids: Vec<&str> = home["servers"]
			.as_array()
			.unwrap()
			.iter()
			.map(|server| server["id"].as_str().unwrap())
			.collect();
		assert_eq!(ids, vec!["12", "11", "10"]);
		assert!(home["servers"]
			.as_array()
			.unwrap()
			.iter()
			.all(|server| server["voice_active"] == false));
	}

	#[test]
	fn voice_updates_refresh_home_voice_badge() {
		let (mut controller, rx, _runtime) = test_controller();
		let mut state = test_support::voice_demo_state();
		state.demo = false;
		state.auth = AuthState::Authenticated;
		state.gateway_connected = true;
		controller.state = state;
		controller.conn = ConnState::Online;
		controller.active_connection = Some(5);
		controller.view = View::Dms;
		let _ = drain_json(&rx);
		let generation = controller.state.generation;
		controller.handle(AppMsg::Net(NetMsg::Event {
			connection: 5,
			generation,
			event: Event::Voice(client_core::voice::Event::Snapshot {
				partial: true,
				guild: Some(Id(10)),
				participants: vec![],
			}),
		}));
		let events = drain_json(&rx);
		let home = events
			.iter()
			.find(|event| event["t"] == "dms_home")
			.expect("voice roster update must re-emit dms_home on Home");
		let server = home["servers"]
			.as_array()
			.unwrap()
			.iter()
			.find(|server| server["id"] == "10")
			.unwrap();
		assert_eq!(server["voice_active"], true);
	}

	#[test]
	fn one_connection_rule_plans_leave_before_new_call() {
		assert_eq!(leave_plan(None), None);
		// A failed call is not live: a new call replaces it without a leave handshake.
		assert_eq!(leave_plan(Some((Id(5), 9, true))), None);
		// An active call must be left first; the new start waits for its Departed event.
		assert_eq!(leave_plan(Some((Id(5), 9, false))), Some((Id(5), 9)));
		assert_eq!(leave_plan(Some((Id(5), 9, false))), Some((Id(5), 9)));
		assert!(departure_matches(Some((Id(5), 9)), Id(5), 9));
		assert!(!departure_matches(Some((Id(5), 9)), Id(5), 10));
		assert!(!departure_matches(Some((Id(5), 9)), Id(6), 9));
		assert!(!departure_matches(None, Id(5), 9));
	}
}
