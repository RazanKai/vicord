//! Runtime-side voice media: owns at most one `discord-voice` media task, the CPAL microphone
//! thread and the playback bridge that forwards mixed 48 kHz mono frames to the mod pipe.
use crate::{
	app::{AppMsg, VoiceNotice},
	mic,
	protocol::Output,
};
use client_core::voice::VoiceConnection;
use std::sync::{
	Arc,
	atomic::{AtomicBool, Ordering},
};
use std::time::Duration;
use tokio::{sync::{mpsc, watch}, task::JoinHandle};

pub enum VoiceRtCmd {
	Start {
		connection: u64,
		generation: u64,
		credentials: VoiceConnection,
		muted: bool,
		bitrate: Option<u32>,
	},
	Controls {
		muted: bool,
		bitrate: Option<u32>,
	},
	/// Start microphone capture once the call's media is actually ready (peer connected);
	/// ringing/waiting calls stay cheap with no mic/RNNoise threads running.
	StartCapture,
	/// Microphone PCM sent by the mod (protocol kind 3), used when CPAL capture is unavailable.
	MicFrame(Vec<f32>),
	Stop,
	Shutdown,
}

struct Active {
	connection: u64,
	generation: u64,
	channel: model::Id,
	request: u64,
	controls: watch::Sender<discord_voice::Controls>,
	task: JoinHandle<()>,
	mic_thread: Option<mic::Handles>,
	mic_stop: Arc<AtomicBool>,
	mic_failed: Arc<AtomicBool>,
	playback_stop: Arc<AtomicBool>,
	playback_thread: Option<std::thread::JoinHandle<()>>,
	capture: std::sync::mpsc::SyncSender<mic::Frame>,
}

struct Runtime {
	active: Option<Active>,
}

impl Runtime {
	fn start_capture(&mut self) {
		let Some(active) = &mut self.active else {
			return;
		};
		if active.mic_thread.is_some() || active.mic_stop.load(Ordering::Relaxed) {
			return;
		}
		active.mic_thread = Some(mic::spawn(
			active.capture.clone(),
			active.mic_stop.clone(),
			active.mic_failed.clone(),
		));
	}

	fn stop(&mut self) {
		let Some(active) = self.active.take() else {
			return;
		};
		// Stop the playback bridge first so no stale PCM frame can be forwarded after a hangup,
		// then cancel the media task and stop microphone capture.
		active.playback_stop.store(true, Ordering::Relaxed);
		active.task.abort();
		active.mic_stop.store(true, Ordering::Relaxed);
		if let Some(threads) = active.mic_thread {
			threads.join();
		}
		if let Some(thread) = active.playback_thread {
			let _ = thread.join();
		}
	}

	fn start(
		&mut self,
		connection: u64,
		generation: u64,
		credentials: VoiceConnection,
		muted: bool,
		bitrate: Option<u32>,
		output: &Output,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
	) {
		self.stop();
		let channel = credentials.channel;
		let request = credentials.request;
		let (capture_tx, capture_rx) = std::sync::mpsc::sync_channel::<mic::Frame>(8);
		let (playback_tx, playback_rx) =
			std::sync::mpsc::sync_channel::<discord_voice::PlaybackFrame>(8);
		let playback_output = output.clone();
		let playback_stop = Arc::new(AtomicBool::new(false));
		let playback_stop_thread = playback_stop.clone();
		let playback_thread = std::thread::Builder::new()
			.name("vicord-playback".into())
			.spawn(move || {
				while !playback_stop_thread.load(Ordering::Relaxed) {
					match playback_rx.recv_timeout(Duration::from_millis(20)) {
						Ok(frame) => {
							if !playback_stop_thread.load(Ordering::Relaxed) {
								playback_output.send_pcm(&frame.samples);
							}
						}
						Err(std::sync::mpsc::RecvTimeoutError::Timeout) => continue,
						Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => break,
					}
				}
			})
			.ok();
		let mic_stop = Arc::new(AtomicBool::new(false));
		let mic_failed = Arc::new(AtomicBool::new(false));
		// Microphone capture starts lazily on `VoiceRtCmd::StartCapture` (when media is ready /
		// the peer has actually joined), so ringing or waiting in an empty call costs no
		// RNNoise/mic CPU while there is nobody to talk to.
		let mic_thread = None;
		let (controls, controls_rx) = watch::channel(discord_voice::Controls {
			muted,
			channel_bitrate: bitrate,
			..Default::default()
		});
		let emit_tx = to_controller.clone();
		let closure_tx = emit_tx.clone();
		let task = tokio::spawn(async move {
			let result = discord_voice::run(
				credentials,
				capture_rx,
				playback_tx,
				controls_rx,
				move |status| {
					let notice = match status {
						discord_voice::Status::TransportReady => VoiceNotice::TransportReady {
							connection,
							generation,
							channel,
							request,
							revision: 0,
						},
						discord_voice::Status::Connecting => VoiceNotice::Progress {
							connection,
							generation,
							channel,
							request,
							phase: client_core::voice::Phase::ConnectingTransport,
						},
						discord_voice::Status::Discovering => VoiceNotice::Progress {
							connection,
							generation,
							channel,
							request,
							phase: client_core::voice::Phase::Discovering,
						},
						discord_voice::Status::Securing => VoiceNotice::Progress {
							connection,
							generation,
							channel,
							request,
							phase: client_core::voice::Phase::Securing,
						},
						discord_voice::Status::WaitingForPeer => VoiceNotice::WaitingForPeer {
							connection,
							generation,
							channel,
							request,
						},
						discord_voice::Status::Ready { privacy_code } => VoiceNotice::MediaReady {
							connection,
							generation,
							channel,
							request,
							privacy_code,
						},
						discord_voice::Status::Speaking(users) => VoiceNotice::Speaking {
							connection,
							generation,
							channel,
							request,
							users: users.to_vec(),
						},
						discord_voice::Status::RemoteAudio | discord_voice::Status::Latency(_) => {
							return Ok(());
						}
					};
					let _ = closure_tx.send(AppMsg::Voice(notice));
					Ok(())
				},
			)
			.await;
			if let Err(message) = result {
				let _ = emit_tx.send(AppMsg::Voice(VoiceNotice::Failed {
					connection,
					generation,
					channel,
					request,
					message: message.to_owned(),
				}));
			}
		});
		self.active = Some(Active {
			connection,
			generation,
			channel,
			request,
			controls,
			task,
			mic_thread,
			mic_stop,
			mic_failed,
			playback_stop,
			playback_thread,
			capture: capture_tx,
		});
	}
}

/// Spawn the voice runtime task; returns the command sender.
pub fn spawn(
	runtime: &tokio::runtime::Handle,
	output: Output,
	to_controller: std::sync::mpsc::Sender<AppMsg>,
) -> mpsc::UnboundedSender<VoiceRtCmd> {
	let (tx, mut rx) = mpsc::unbounded_channel::<VoiceRtCmd>();
	runtime.spawn(async move {
		let mut rt = Runtime { active: None };
		while let Some(command) = rx.recv().await {
			match command {
				VoiceRtCmd::Start {
					connection,
					generation,
					credentials,
					muted,
					bitrate,
				} => rt.start(
					connection,
					generation,
					credentials,
					muted,
					bitrate,
					&output,
					&to_controller,
				),
				VoiceRtCmd::Controls { muted, bitrate } => {
					if let Some(active) = &rt.active {
						active.controls.send_if_modified(|controls| {
							if controls.muted == muted && controls.channel_bitrate == bitrate {
								false
							} else {
								controls.muted = muted;
								controls.channel_bitrate = bitrate;
								true
							}
						});
					}
				}
				VoiceRtCmd::StartCapture => rt.start_capture(),
				VoiceRtCmd::MicFrame(samples) => {
					if let Some(active) = &rt.active
						&& active.mic_failed.load(Ordering::Relaxed)
					{
						for frame in mic::chunk_frames(&samples) {
							let _ = active.capture.try_send(frame);
						}
					}
				}
				VoiceRtCmd::Stop => rt.stop(),
				VoiceRtCmd::Shutdown => {
					rt.stop();
					break;
				}
			}
		}
		rt.stop();
	});
	tx
}
