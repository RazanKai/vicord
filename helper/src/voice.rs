//! Controller-side call state helpers: the protocol `call` object and local media bookkeeping.
use crate::viewmodel;
use client_core::{State, voice::Phase};
use model::Id;
use serde_json::{Value, json};
use std::time::Instant;

/// One local media negotiation/connection attempt, filled as voice Gateway events arrive.
pub struct LocalCall {
	pub connection: u64,
	pub generation: u64,
	pub channel: Id,
	pub request: u64,
	pub ring: bool,
	pub started: Instant,
	pub session: Option<client_core::voice::Secret>,
	pub server: Option<(client_core::voice::Secret, String)>,
	pub negotiation_revision: Option<u64>,
	pub started_media: bool,
	pub confirmed: bool,
	pub media_ready: bool,
	pub waiting_for_peer: bool,
	pub privacy_code: String,
	pub ring_sent: bool,
}

impl LocalCall {
	pub fn new(
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		ring: bool,
	) -> Self {
		Self {
			connection,
			generation,
			channel,
			request,
			ring,
			started: Instant::now(),
			session: None,
			server: None,
			negotiation_revision: None,
			started_media: false,
			confirmed: false,
			media_ready: false,
			waiting_for_peer: false,
			privacy_code: String::new(),
			ring_sent: false,
		}
	}

	pub fn matches(&self, channel: Id, request: u64) -> bool {
		self.channel == channel && self.request == request
	}

	pub fn has_credentials(&self) -> bool {
		self.session.is_some() && self.server.is_some()
	}
}

pub fn idle_call_json(muted: bool) -> Value {
	json!({
		"state": "idle",
		"kind": "none",
		"id": "",
		"title": "",
		"subtitle": "",
		"guild": "",
		"channel": "",
		"participants": [],
		"started_at": 0u64,
		"muted": muted,
		"privacy_code": "",
	})
}

fn participant_names(state: &State, channel: Id, guild: Option<Id>) -> Vec<String> {
	let own = state.user.as_ref().map(|user| user.id);
	if let Some(guild) = guild {
		return viewmodel::voice_members(state, guild, channel);
	}
	let mut names: Vec<String> = Vec::new();
	for participant in state.voice.dm_participants(channel) {
		if Some(participant.user) == own {
			continue;
		}
		let name = state
			.channel(channel)
			.and_then(|known| {
				known
					.recipients
					.iter()
					.find(|user| user.id == participant.user)
			})
			.map(|user| state.user_display_name(user).to_owned());
		if let Some(name) = name
			&& !names.contains(&name)
		{
			names.push(name);
		}
	}
	if names.is_empty()
		&& let Some(known) = state.channel(channel)
	{
		for user in &known.recipients {
			if Some(user.id) == own {
				continue;
			}
			let name = state.user_display_name(user).to_owned();
			if !names.contains(&name) {
				names.push(name);
			}
		}
	}
	names.truncate(64);
	names
}

/// Current call object: active call > incoming call > idle.
pub fn call_json(state: &State, privacy_code: &str, muted_pref: bool) -> Value {
	call_json_from(state, privacy_code, muted_pref, None)
}

/// As [`call_json`], with a stable `started_at` timestamp recorded by the controller.
pub fn call_json_from(
	state: &State,
	privacy_code: &str,
	muted_pref: bool,
	started_at_hint: Option<u64>,
) -> Value {
	if let Some(call) = state
		.voice
		.active
		.as_ref()
		.filter(|call| call.phase != Phase::Failed)
	{
		let channel = state.channel(call.channel);
		let kind = if call.guild.is_some() {
			"guild"
		} else if channel.is_some_and(|channel| channel.kind == 3) {
			"group"
		} else {
			"dm"
		};
		let title;
		let subtitle;
		let guild_name;
		let channel_name;
		let participants;
		if let Some(guild_id) = call.guild {
			let guild = state.guild(guild_id);
			let name = channel.map(|c| c.name.clone()).unwrap_or_default();
			title = format!("#{name}");
			subtitle = guild.map(|guild| guild.name.clone()).unwrap_or_default();
			guild_name = subtitle.clone();
			channel_name = name;
			participants = participant_names(state, call.channel, Some(guild_id));
		} else {
			let named = channel.map(|channel| viewmodel::conversation_name(state, channel));
			title = named.unwrap_or_else(|| "Voice call".into());
			subtitle = if kind == "group" {
				let count = state
					.channel(call.channel)
					.map(|channel| {
						let own = state.user.as_ref().map(|user| user.id);
						channel
							.recipients
							.iter()
							.filter(|user| Some(user.id) != own)
							.count()
							+ 1
					})
					.unwrap_or(2);
				format!("{count} people")
			} else {
				"Voice call".into()
			};
			guild_name = String::new();
			channel_name = String::new();
			participants = participant_names(state, call.channel, None);
		}
		let state_name = match call.phase {
			Phase::Ringing => "ringing_out",
			Phase::Connecting
			| Phase::ConnectingTransport
			| Phase::Discovering
			| Phase::OpeningAudio
			| Phase::Securing => "connecting",
			Phase::Connected | Phase::Waiting => "connected",
			Phase::Failed => "idle",
		};
		let started_at = call
			.connected_at
			.map(|at| {
				started_at_hint.unwrap_or_else(|| {
					let elapsed = at.elapsed().as_millis() as u64;
					unix_ms().saturating_sub(elapsed)
				})
			})
			.unwrap_or(0);
		return json!({
			"state": state_name,
			"kind": kind,
			"id": call.channel.to_string(),
			"title": title,
			"subtitle": subtitle,
			"guild": guild_name,
			"channel": channel_name,
			"participants": participants,
			"started_at": started_at,
			"muted": call.muted || call.server_muted || muted_pref,
			"privacy_code": privacy_code,
		});
	}
	if let Some(channel_id) = state.voice.incoming
		&& let Some(channel) = state.channel(channel_id)
	{
		let kind = if channel.kind == 3 { "group" } else { "dm" };
		let title = viewmodel::conversation_name(state, channel);
		let subtitle = if kind == "group" {
			let own = state.user.as_ref().map(|user| user.id);
			let count = channel
				.recipients
				.iter()
				.filter(|user| Some(user.id) != own)
				.count()
				+ 1;
			format!("{count} people")
		} else {
			"Voice call".into()
		};
		return json!({
			"state": "ringing_in",
			"kind": kind,
			"id": channel.id.to_string(),
			"title": title,
			"subtitle": subtitle,
			"guild": "",
			"channel": "",
			"participants": participant_names(state, channel.id, None),
			"started_at": 0u64,
			"muted": muted_pref,
			"privacy_code": "",
		});
	}
	idle_call_json(muted_pref)
}

/// Channel id the current call object belongs to (active call, else incoming call).
pub fn call_channel(state: &State) -> Option<Id> {
	if let Some(call) = state
		.voice
		.active
		.as_ref()
		.filter(|call| call.phase != Phase::Failed)
	{
		return Some(call.channel);
	}
	state.voice.incoming
}

pub fn unix_ms() -> u64 {
	std::time::SystemTime::now()
		.duration_since(std::time::UNIX_EPOCH)
		.unwrap_or_default()
		.as_millis() as u64
}

#[cfg(test)]
mod tests {
	use super::*;
	use client_core::voice::Phase;

	#[test]
	fn mock_call_states_map_to_protocol_states() {
		let mut state = test_support::call_demo_state();
		let call = state.voice.active.as_mut().unwrap();
		call.phase = Phase::Ringing;
		assert_eq!(call_json(&state, "", false)["state"], "ringing_out");
		for phase in [
			Phase::Connecting,
			Phase::ConnectingTransport,
			Phase::Discovering,
			Phase::OpeningAudio,
			Phase::Securing,
		] {
			state.voice.active.as_mut().unwrap().phase = phase;
			assert_eq!(call_json(&state, "", false)["state"], "connecting");
		}
		state.voice.active.as_mut().unwrap().phase = Phase::Waiting;
		assert_eq!(call_json(&state, "", false)["state"], "connected");
		state.voice.active.as_mut().unwrap().phase = Phase::Connected;
		assert_eq!(call_json(&state, "", false)["state"], "connected");
		assert_eq!(call_channel(&state), Some(Id(22)));

		// Incoming ring while no local call is active.
		state.voice.active = None;
		state.voice.incoming = Some(Id(22));
		let incoming = call_json(&state, "", false);
		assert_eq!(incoming["state"], "ringing_in");
		assert_eq!(incoming["kind"], "dm");
		assert_eq!(call_channel(&state), Some(Id(22)));

		// Nothing active or incoming: idle call object.
		state.voice.incoming = None;
		assert_eq!(call_json(&state, "", true)["state"], "idle");
		assert_eq!(call_json(&state, "", true)["kind"], "none");
		assert_eq!(call_json(&state, "", true)["muted"], true);
		assert_eq!(call_channel(&state), None);
	}

	#[test]
	fn local_call_matches_requests_and_credentials() {
		let mut local = LocalCall::new(3, 7, Id(22), 9, true);
		assert!(local.matches(Id(22), 9));
		assert!(!local.matches(Id(22), 10));
		assert!(!local.matches(Id(23), 9));
		assert!(!local.has_credentials());
		local.session = Some(client_core::voice::Secret::new("session".repeat(4)).unwrap());
		assert!(!local.has_credentials());
		local.server = Some((
			client_core::voice::Secret::new("token".repeat(4)).unwrap(),
			"wss://voice.discord.media".into(),
		));
		assert!(local.has_credentials());
		assert!(!local.started_media && !local.confirmed && !local.media_ready);
	}
}
