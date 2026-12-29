//! Messages passed between the bridge controller thread and the tokio runtime side.
use crate::{
	images::{AnimationResult, ImageResult},
	session::LoginReport,
};
use client_core::{
	Event,
	auth::{Failure, SessionSecret},
};
use model::Id;
use std::sync::Arc;

pub enum AppMsg {
	/// Parsed kind-1 JSON command from the mod.
	Mod(serde_json::Value),
	Net(NetMsg),
	Login(LoginReport),
	/// A validated-looking token candidate from the login flow, to be proven with READY.
	TokenCandidate {
		secret: Arc<SessionSecret>,
	},
	Image(ImageResult),
	Animation(AnimationResult),
	Voice(VoiceNotice),
	StdinClosed,
}

pub enum NetMsg {
	Event {
		connection: u64,
		generation: u64,
		event: Event,
	},
	Terminal {
		connection: u64,
		generation: u64,
		failure: Failure,
		ready: bool,
		expiry: Option<String>,
	},
	SendThrottled {
		connection: u64,
		nonce: String,
	},
	/// Latest-message preview fetched over REST for a DM/group row.
	Preview {
		connection: u64,
		channel: Id,
		preview: crate::viewmodel::Preview,
	},
}

#[derive(Debug, Clone)]
pub enum VoiceNotice {
	TransportReady {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		revision: u64,
	},
	Progress {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		phase: client_core::voice::Phase,
	},
	WaitingForPeer {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
	},
	MediaReady {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		privacy_code: Option<String>,
	},
	Failed {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		message: String,
	},
	Speaking {
		connection: u64,
		generation: u64,
		channel: Id,
		request: u64,
		users: Vec<u64>,
	},
}
