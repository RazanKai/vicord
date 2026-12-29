#![allow(dead_code)]
//! Audio-only Discord DM and guild voice media (trimmed from Serein for Vicord).
//!
//! Video, camera, screen share and desktop audio device code are removed. The transport is
//! device-free: 48 kHz mono f32 20 ms PCM enters on a channel and mixed playback leaves on
//! another. No bot manager, relay, recording or key persistence.
mod activity;
mod capture;
mod crypto;
mod diagnostics;
mod jitter;
mod limiter;
mod microphone;
mod mixer;
mod presentation;
mod timer;
mod transport;
pub use crypto::Identity;
pub use presentation::{PlaybackFrame, Presentation};
pub use transport::{DISCONNECTED_BY_DISCORD, run, run_with_identity};

pub type Frame = [f32; 960];
#[derive(Clone, Copy)]
pub struct Controls {
	pub muted: bool,
	/// Speaking detection threshold for the local ring and the outgoing notification;
	/// independent of received participants.
	pub activity_threshold_db: i16,
	/// Held Push to Talk: an unmuted microphone announces speaking while its frames keep
	/// arriving, even in silence, as the official client does while the key is held.
	pub push_to_talk: bool,
	/// Zero means off; a new value invalidates frames from the previous camera instance.
	pub camera: u64,
	pub camera_rate: model::voice_settings::CameraFrameRate,
	pub deafened: bool,
	/// Session-only playback percentages (0–200); zero user IDs are unused.
	pub user_volumes: [(u64, u16); 64],
	/// Speaker volume percentage (0–200) for call audio, applied before the limiter.
	pub output_volume: u16,
	/// Microphone encoding; may change during the call.
	pub microphone: model::voice_settings::MicrophoneQuality,
	/// The call channel's bitrate in bits per second; None for DMs or when unknown.
	pub channel_bitrate: Option<u32>,
}
impl Default for Controls {
	fn default() -> Self {
		Self {
			muted: false,
			activity_threshold_db: -45,
			push_to_talk: false,
			camera: 0,
			camera_rate: model::voice_settings::CameraFrameRate::default(),
			deafened: false,
			user_volumes: [(0, 100); 64],
			output_volume: 100,
			microphone: Default::default(),
			channel_bitrate: None,
		}
	}
}
pub enum Status {
	Connecting,
	Discovering,
	TransportReady,
	Securing,
	WaitingForPeer,
	Ready {
		/// `None` when a guild Stage channel uses transport encryption without DAVE E2EE.
		privacy_code: Option<String>,
	},
	RemoteAudio,
	/// Round trip on the call's signaling socket. Cleared when the socket is replaced.
	Latency(Option<std::time::Duration>),
	/// Latest active user IDs, zero-padded: this account and every decoded voice.
	Speaking(Box<[u64; 64]>),
}
