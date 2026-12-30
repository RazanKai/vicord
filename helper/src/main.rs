#![allow(dead_code)]
//! Vicord bridge helper: runs headless next to GTA VI / PengVIn and talks to the native Vicord
//! mod over stdin/stdout frames. See `specs/vicord/protocol.md` and `README.md`.
mod app;
mod attach_page;
mod controller;
mod demo;
mod emoji_text;
mod images;
mod login_page;
mod mic;
mod net;
mod protocol;
mod session;
mod store;
mod viewmodel;
mod voice;
mod voice_rt;

use crate::{
	app::AppMsg,
	images::Registry,
	protocol::{KIND_JSON, KIND_MIC, Output},
	voice_rt::VoiceRtCmd,
};
use std::{
	io::{self, BufReader},
	time::Duration,
};

struct Args {
	data_dir: Option<String>,
	demo: bool,
	selftest: bool,
	no_browser: bool,
}

fn parse_args() -> Args {
	let mut args = Args {
		data_dir: None,
		demo: std::env::var("VICORD_DEMO").is_ok_and(|value| value == "1" || value == "true"),
		selftest: false,
		no_browser: std::env::var_os("VICORD_NO_BROWSER").is_some(),
	};
	let mut iter = std::env::args().skip(1);
	while let Some(arg) = iter.next() {
		match arg.as_str() {
			"--data-dir" => {
				args.data_dir = iter.next();
			}
			"--demo" => args.demo = true,
			"--selftest" => args.selftest = true,
			"--no-browser" => args.no_browser = true,
			other => {
				if let Some(value) = other.strip_prefix("--data-dir=") {
					args.data_dir = Some(value.to_owned());
				}
			}
		}
	}
	args
}

/// Lower the helper's CPU scheduling priority (best effort) so background Discord/voice work
/// can never steal CPU time from the game's frame thread when the CPU is busy. Audio/network
/// work remains timely because the helper sleeps most of the time and buffers 20 ms frames.
fn lower_priority() {
	let pid = std::process::id().to_string();
	let _ = std::process::Command::new("renice")
		.args(["-n", "5", "-p", &pid])
		.stdin(std::process::Stdio::null())
		.stdout(std::process::Stdio::null())
		.stderr(std::process::Stdio::null())
		.status();
}

fn main() {
	lower_priority();
	let args = parse_args();
	if args.selftest {
		std::process::exit(run_selftest());
	}
	let data_dir = store::data_dir(args.data_dir.as_deref());
	let output = Output::stdout();
	let (to_controller, rx) = std::sync::mpsc::channel::<AppMsg>();

	if args.demo {
		spawn_stdin_reader(to_controller, None, true);
		demo::run(output, rx);
		return;
	}

	let runtime = match tokio::runtime::Builder::new_multi_thread()
		.worker_threads(2)
		.enable_all()
		.thread_name("vicord-net")
		.build()
	{
		Ok(runtime) => runtime,
		Err(error) => {
			eprintln!("vicord-helper: could not start runtime: {error}");
			std::process::exit(1);
		}
	};
	let handle = runtime.handle().clone();

	// Image fetch worker: jobs → runtime → AppMsg::Image / AppMsg::Animation.
	let (image_jobs, image_jobs_rx) = tokio::sync::mpsc::unbounded_channel::<images::Job>();
	let (image_results, mut image_results_rx) =
		tokio::sync::mpsc::unbounded_channel::<images::MediaResult>();
	images::spawn_worker(&handle, image_jobs_rx, image_results);
	{
		let to_controller = to_controller.clone();
		handle.spawn(async move {
			while let Some(result) = image_results_rx.recv().await {
				let message = match result {
					images::MediaResult::Static(result) => AppMsg::Image(result),
					images::MediaResult::Animation(result) => AppMsg::Animation(result),
				};
				if to_controller.send(message).is_err() {
					break;
				}
			}
		});
	}

	let login = session::spawn(&handle, to_controller.clone(), !args.no_browser);
	let voice_commands = voice_rt::spawn(&handle, output.clone(), to_controller.clone());
	let images = Registry::new(image_jobs);
	let controller = controller::Controller::new(
		output,
		to_controller.clone(),
		data_dir,
		handle,
		login,
		voice_commands.clone(),
		images,
		!args.no_browser,
	);
	spawn_stdin_reader(to_controller, Some(voice_commands), false);
	controller.run(rx);
	// Clean exit on stdin EOF: no joins that could hang past the mod's 2 s budget.
	runtime.shutdown_timeout(Duration::from_millis(300));
}

/// Read framed commands from stdin on a dedicated thread. JSON frames go to the controller;
/// microphone PCM frames go straight to the voice runtime when present.
fn spawn_stdin_reader(
	to_controller: std::sync::mpsc::Sender<AppMsg>,
	voice: Option<tokio::sync::mpsc::UnboundedSender<VoiceRtCmd>>,
	demo: bool,
) {
	let _ = std::thread::Builder::new()
		.name("vicord-in".into())
		.spawn(move || {
			let stdin = io::stdin();
			let mut reader = BufReader::new(stdin.lock());
			loop {
				match protocol::read_frame(&mut reader) {
					Ok(Some(frame)) => match frame.kind {
						KIND_JSON => match serde_json::from_slice::<serde_json::Value>(&frame.payload) {
							Ok(value) => {
								if to_controller.send(AppMsg::Mod(value)).is_err() {
									break;
								}
							}
							Err(_) => {
								eprintln!("vicord-helper: ignoring malformed JSON command frame");
							}
						},
						KIND_MIC if !demo => {
							if let Some(voice) = &voice {
								let samples = protocol::decode_pcm(&frame.payload);
								let _ = voice.send(VoiceRtCmd::MicFrame(samples));
							}
						}
						_ => {}
					},
					Ok(None) => break,
					Err(error) => {
						eprintln!("vicord-helper: input closed: {error}");
						break;
					}
				}
			}
			let _ = to_controller.send(AppMsg::StdinClosed);
		});
}

/// Spawn the real binary in `--demo` mode, drive the handshake and commands, check the
/// protocol responses and that it exits cleanly on stdin EOF.
fn run_selftest() -> i32 {
	use protocol::{
		KIND_ANIM, KIND_IMAGE, decode_animation_frame, decode_image_frame, encode_frame,
		read_frame,
	};
	use std::{
		io::Write,
		process::{Command, Stdio},
		time::Instant,
	};
	let dir = std::env::temp_dir().join(format!("vicord-selftest-{}", std::process::id()));
	let _ = std::fs::remove_dir_all(&dir);
	let Ok(exe) = std::env::current_exe() else {
		eprintln!("selftest: current_exe unavailable");
		return 1;
	};
	let mut child = match Command::new(exe)
		.arg("--demo")
		.arg("--data-dir")
		.arg(&dir)
		.stdin(Stdio::piped())
		.stdout(Stdio::piped())
		.stderr(Stdio::inherit())
		.spawn()
	{
		Ok(child) => child,
		Err(error) => {
			eprintln!("selftest: spawn failed: {error}");
			return 1;
		}
	};
	let mut stdin = child.stdin.take().expect("stdin");
	let stdout = child.stdout.take().expect("stdout");
	let mut reader = BufReader::new(stdout);
	let send = |stdin: &mut std::process::ChildStdin, value: &serde_json::Value| {
		let payload = serde_json::to_vec(value).unwrap();
		stdin.write_all(&encode_frame(KIND_JSON, &payload)).unwrap();
		stdin.flush().unwrap();
	};
	let mut seen_hello = false;
	let mut seen_online = false;
	let mut seen_home = false;
	let mut seen_pong = false;
	let mut images = 0;
	let mut animations = 0;
	let mut failures: Vec<String> = Vec::new();
	send(
		&mut stdin,
		&serde_json::json!({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"}),
	);
	let deadline = Instant::now() + Duration::from_secs(8);
	let mut opened = false;
	while Instant::now() < deadline {
		if !opened && seen_hello {
			send(&mut stdin, &serde_json::json!({"t": "open", "view": "dms"}));
			send(&mut stdin, &serde_json::json!({"t": "ping"}));
			opened = true;
		}
		match read_frame(&mut reader) {
			Ok(Some(frame)) => {
				if frame.kind == KIND_IMAGE {
					if decode_image_frame(&frame.payload).is_some() {
						images += 1;
					} else {
						failures.push("malformed image frame".into());
					}
				} else if frame.kind == KIND_ANIM {
					if decode_animation_frame(&frame.payload).is_some() {
						animations += 1;
					} else {
						failures.push("malformed animation frame".into());
					}
				} else if frame.kind == KIND_JSON {
					let Ok(value) = serde_json::from_slice::<serde_json::Value>(&frame.payload) else {
						failures.push("malformed JSON frame".into());
						continue;
					};
					match value["t"].as_str().unwrap_or("") {
						"hello_ok" => seen_hello = true,
						"status" if value["state"] == "online" => {
							seen_online = value["account"]["display"] == "Nazar";
						}
						"dms_home" => {
							seen_home = value["items"].as_array().is_some_and(|items| items.len() == 5)
								&& value["servers"].as_array().is_some_and(|servers| servers.len() == 2);
						}
						"pong" => seen_pong = true,
						_ => {}
					}
				}
				if seen_hello
					&& seen_online
					&& seen_home
					&& seen_pong
					&& images >= 10
					&& animations >= 1
				{
					break;
				}
			}
			Ok(None) => {
				failures.push("helper closed stdout early".into());
				break;
			}
			Err(error) => {
				failures.push(format!("read error: {error}"));
				break;
			}
		}
	}
	if !seen_hello {
		failures.push("missing hello_ok".into());
	}
	if !seen_online {
		failures.push("missing online status for Nazar".into());
	}
	if !seen_home {
		failures.push("missing dms_home with 2 servers and 5 items".into());
	}
	if !seen_pong {
		failures.push("missing pong".into());
	}
	if images < 10 {
		failures.push(format!("expected 10 image frames, saw {images}"));
	}
	if animations < 1 {
		failures.push(format!("expected at least 1 animation frame, saw {animations}"));
	}
	// Commands exercising a conversation and sending a message.
	send(&mut stdin, &serde_json::json!({"t": "open", "view": "channel", "id": "200000000000000001"}));
	send(&mut stdin, &serde_json::json!({"t": "send", "channel": "200000000000000001", "text": "selftest hello"}));
	let mut seen_channel = false;
	let mut seen_message = false;
	let extra_deadline = Instant::now() + Duration::from_secs(3);
	while Instant::now() < extra_deadline && !(seen_channel && seen_message) {
		match read_frame(&mut reader) {
			Ok(Some(frame)) if frame.kind == KIND_JSON => {
				let Ok(value) = serde_json::from_slice::<serde_json::Value>(&frame.payload) else {
					continue;
				};
				match value["t"].as_str().unwrap_or("") {
					"channel" if value["id"] == "200000000000000001" => {
						seen_channel = value["messages"].as_array().is_some_and(|m| m.len() >= 8);
					}
					"message" if value["message"]["text"] == "selftest hello" => seen_message = true,
					_ => {}
				}
			}
			Ok(Some(_)) => {}
			_ => break,
		}
	}
	if !seen_channel {
		failures.push("missing channel snapshot with messages".into());
	}
	if !seen_message {
		failures.push("missing echoed own message".into());
	}
	// EOF must make the helper exit cleanly within 2 seconds.
	drop(stdin);
	let exit_deadline = Instant::now() + Duration::from_secs(2);
	let status = loop {
		match child.try_wait() {
			Ok(Some(status)) => break Some(status),
			Ok(None) if Instant::now() < exit_deadline => {
				std::thread::sleep(Duration::from_millis(20));
			}
			_ => break None,
		}
	};
	match status {
		Some(status) if status.success() => {}
		Some(status) => failures.push(format!("helper exited with {status}")),
		None => {
			let _ = child.kill();
			failures.push("helper did not exit within 2 s of stdin EOF".into());
		}
	}
	let _ = std::fs::remove_dir_all(&dir);
	if failures.is_empty() {
		println!("vicord-helper selftest: ok (demo handshake, views, images, send, EOF exit)");
		0
	} else {
		for failure in failures {
			eprintln!("vicord-helper selftest FAIL: {failure}");
		}
		1
	}
}
