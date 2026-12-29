//! End-to-end tests that spawn the real `vicord-helper` binary and talk the framed pipe
//! protocol over stdin/stdout. No network or Discord credentials are used.
use serde_json::{Value, json};
use std::{
	io::{BufReader, Write},
	process::{Child, ChildStdin, ChildStdout, Command, Stdio},
	time::{Duration, Instant},
};

const KIND_JSON: u8 = 1;
const KIND_VOICE: u8 = 2;
const KIND_MIC: u8 = 3;
const KIND_IMAGE: u8 = 4;
const KIND_ANIM: u8 = 5;

fn encode(kind: u8, payload: &[u8]) -> Vec<u8> {
	let mut out = Vec::with_capacity(5 + payload.len());
	out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
	out.push(kind);
	out.extend_from_slice(payload);
	out
}

fn read_frame(reader: &mut BufReader<ChildStdout>) -> std::io::Result<Option<(u8, Vec<u8>)>> {
	use std::io::Read;
	let mut header = [0u8; 5];
	let mut got = 0;
	while got < 5 {
		match reader.read(&mut header[got..])? {
			0 if got == 0 => return Ok(None),
			0 => return Err(std::io::Error::new(std::io::ErrorKind::UnexpectedEof, "header")),
			n => got += n,
		}
	}
	let len = u32::from_le_bytes([header[0], header[1], header[2], header[3]]) as usize;
	let kind = header[4];
	let mut payload = vec![0u8; len];
	reader.read_exact(&mut payload)?;
	Ok(Some((kind, payload)))
}

struct Helper {
	child: Child,
	stdin: Option<ChildStdin>,
	reader: BufReader<ChildStdout>,
}

impl Helper {
	fn spawn(args: &[&str], envs: &[(&str, &str)]) -> Self {
		let mut command = Command::new(env!("CARGO_BIN_EXE_vicord-helper"));
		command
			.args(args)
			.stdin(Stdio::piped())
			.stdout(Stdio::piped())
			.stderr(Stdio::null());
		for (key, value) in envs {
			command.env(key, value);
		}
		let mut child = command.spawn().expect("spawn helper");
		let stdin = child.stdin.take().unwrap();
		let reader = BufReader::new(child.stdout.take().unwrap());
		Self {
			child,
			stdin: Some(stdin),
			reader,
		}
	}

	fn send(&mut self, value: &Value) {
		let payload = serde_json::to_vec(value).unwrap();
		let stdin = self.stdin.as_mut().expect("stdin open");
		stdin.write_all(&encode(KIND_JSON, &payload)).unwrap();
		stdin.flush().unwrap();
	}

	fn send_raw(&mut self, kind: u8, payload: &[u8]) {
		let stdin = self.stdin.as_mut().expect("stdin open");
		stdin.write_all(&encode(kind, payload)).unwrap();
		stdin.flush().unwrap();
	}

	fn next_frame(&mut self, timeout: Duration) -> Option<(u8, Vec<u8>)> {
		// stdout reads are blocking; tests only read after sending a command that yields data.
		let _ = timeout;
		read_frame(&mut self.reader).ok().flatten()
	}

	fn next_json(&mut self) -> Value {
		loop {
			let (kind, payload) = self.next_frame(Duration::from_secs(5)).expect("frame");
			if kind == KIND_JSON {
				return serde_json::from_slice(&payload).unwrap();
			}
		}
	}

	fn wait_for(&mut self, predicate: impl Fn(&Value) -> bool) -> Value {
		for _ in 0..200 {
			let value = self.next_json();
			if predicate(&value) {
				return value;
			}
		}
		panic!("expected event not seen");
	}

	fn close_stdin_and_wait(&mut self) -> (bool, Duration) {
		drop(self.stdin.take());
		let started = Instant::now();
		loop {
			match self.child.try_wait().unwrap() {
				Some(status) => return (status.success(), started.elapsed()),
				None if started.elapsed() > Duration::from_secs(2) => {
					let _ = self.child.kill();
					return (false, started.elapsed());
				}
				None => std::thread::sleep(Duration::from_millis(10)),
			}
		}
	}
}

#[test]
fn demo_mode_serves_protocol_fixtures_and_exits_on_eof() {
	let dir = tempfile::tempdir().unwrap();
	let mut helper = Helper::spawn(
		&["--demo", "--data-dir", dir.path().to_str().unwrap()],
		&[],
	);
	helper.send(&json!({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"}));
	let hello = helper.wait_for(|v| v["t"] == "hello_ok");
	assert_eq!(hello["proto"], 1);
	let status = helper.wait_for(|v| v["t"] == "status");
	assert_eq!(status["state"], "online");
	assert_eq!(status["account"]["display"], "Nazar");
	let mut images = 0;
	let mut animations = 0;
	let mut saw_photo = false;
	let mut saw_call_idle = false;
	// Drain startup images / animation / call / unread frames.
	let deadline = Instant::now() + Duration::from_secs(3);
	while Instant::now() < deadline && (images < 10 || animations < 1 || !saw_call_idle) {
		match helper.next_frame(Duration::from_secs(2)) {
			Some((KIND_IMAGE, payload)) => {
				let id = u32::from_le_bytes(payload[0..4].try_into().unwrap());
				let w = u16::from_le_bytes(payload[4..6].try_into().unwrap()) as usize;
				let h = u16::from_le_bytes(payload[6..8].try_into().unwrap()) as usize;
				assert!(id > 0 && w > 0 && h > 0);
				assert_eq!(payload.len(), 8 + w * h * 4);
				if id == 10 {
					assert_eq!((w, h), (240, 160));
					saw_photo = true;
				}
				images += 1;
			}
			Some((KIND_ANIM, payload)) => {
				assert!(payload.len() >= 12);
				let id = u32::from_le_bytes(payload[0..4].try_into().unwrap());
				let w = u16::from_le_bytes(payload[4..6].try_into().unwrap()) as usize;
				let h = u16::from_le_bytes(payload[6..8].try_into().unwrap()) as usize;
				let frames = u16::from_le_bytes(payload[8..10].try_into().unwrap()) as usize;
				assert_eq!(id, 11);
				assert_eq!((w, h, frames), (120, 90, 4));
				assert_eq!(payload.len(), 12 + frames * 2 + frames * w * h * 4);
				animations += 1;
			}
			Some((KIND_JSON, payload)) => {
				let value: Value = serde_json::from_slice(&payload).unwrap();
				if value["t"] == "call" && value["state"] == "idle" {
					saw_call_idle = true;
				}
			}
			_ => break,
		}
	}
	assert_eq!(images, 10);
	assert_eq!(animations, 1);
	assert!(saw_photo);
	assert!(saw_call_idle);

	helper.send(&json!({"t": "open", "view": "dms"}));
	let home = helper.wait_for(|v| v["t"] == "dms_home");
	assert_eq!(home["servers"].as_array().unwrap().len(), 2);
	assert_eq!(home["items"].as_array().unwrap().len(), 5);

	helper.send(&json!({"t": "open", "view": "friends"}));
	let friends = helper.wait_for(|v| v["t"] == "friends");
	assert_eq!(friends["items"].as_array().unwrap().len(), 5);

	helper.send(&json!({"t": "open", "view": "guild", "id": "300000000000000001"}));
	let guild = helper.wait_for(|v| v["t"] == "guild");
	let channels = guild["channels"].as_array().unwrap();
	assert!(channels.iter().any(|c| c["type"] == "voice" && c["members"] == json!(["Alex", "Sam"])));

	helper.send(&json!({"t": "open", "view": "channel", "id": "200000000000000001"}));
	let channel = helper.wait_for(|v| v["t"] == "channel");
	assert!(channel["messages"].as_array().unwrap().len() >= 8);

	helper.send(&json!({"t": "send", "channel": "200000000000000001", "text": "hello from e2e"}));
	let message = helper.wait_for(|v| v["t"] == "message" && v["message"]["own"] == true);
	assert_eq!(message["message"]["text"], "hello from e2e");

	helper.send(&json!({"t": "call_start", "channel": "200000000000000001"}));
	let ringing = helper.wait_for(|v| v["t"] == "call" && v["state"] == "ringing_out");
	assert_eq!(ringing["title"], "Alex");
	let connected = helper.wait_for(|v| v["t"] == "call" && v["state"] == "connected");
	assert!(connected["started_at"].as_u64().unwrap() > 0);
	// PCM tone frames flow while connected.
	let mut pcm = 0;
	let deadline = Instant::now() + Duration::from_secs(2);
	while Instant::now() < deadline && pcm < 3 {
		if let Some((KIND_VOICE, payload)) = helper.next_frame(Duration::from_secs(1)) {
			assert_eq!(payload.len(), 960 * 4);
			pcm += 1;
		}
	}
	assert!(pcm >= 3, "expected PCM frames on an active demo call");
	helper.send(&json!({"t": "call_hangup"}));
	let _ = helper.wait_for(|v| v["t"] == "call" && v["state"] == "idle");

	helper.send(&json!({"t": "ping"}));
	assert_eq!(helper.wait_for(|v| v["t"] == "pong")["t"], "pong");

	let (clean, elapsed) = helper.close_stdin_and_wait();
	assert!(clean, "demo helper must exit cleanly on stdin EOF ({elapsed:?})");
	assert!(elapsed < Duration::from_secs(2));
}

#[test]
fn fresh_install_without_login_is_signed_out_and_exits_on_eof() {
	let dir = tempfile::tempdir().unwrap();
	let mut helper = Helper::spawn(
		&["--data-dir", dir.path().to_str().unwrap()],
		&[("VICORD_NO_BROWSER", "1")],
	);
	helper.send(&json!({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"}));
	let hello = helper.wait_for(|v| v["t"] == "hello_ok");
	assert_eq!(hello["proto"], 1);
	let status = helper.wait_for(|v| v["t"] == "status");
	assert_eq!(status["state"], "signed_out");
	assert!(status.get("account").is_none());
	let login = helper.wait_for(|v| v["t"] == "login");
	assert_eq!(login["state"], "idle");
	let call = helper.wait_for(|v| v["t"] == "call");
	assert_eq!(call["state"], "idle");
	assert_eq!(call["kind"], "none");
	let unread = helper.wait_for(|v| v["t"] == "unread");
	assert_eq!(unread["total"], 0);

	// Unknown frame kinds and microphone PCM are ignored without breaking the stream.
	helper.send_raw(99, b"ignored");
	helper.send_raw(KIND_MIC, &vec![0u8; 960 * 4]);
	helper.send(&json!({"t": "ping"}));
	let pong = helper.wait_for(|v| v["t"] == "pong");
	assert_eq!(pong["t"], "pong");

	// `open` without an account answers with an empty home rather than crashing.
	helper.send(&json!({"t": "open", "view": "dms"}));
	let home = helper.wait_for(|v| v["t"] == "dms_home");
	assert_eq!(home["items"].as_array().unwrap().len(), 0);
	assert_eq!(home["servers"].as_array().unwrap().len(), 0);

	// `image_need` for an unknown id does nothing, and `sign_out` stays signed out.
	helper.send(&json!({"t": "image_need", "id": 42}));
	helper.send(&json!({"t": "sign_out"}));
	let status = helper.wait_for(|v| v["t"] == "status" && v["state"] == "signed_out");
	assert_eq!(status["state"], "signed_out");

	let (clean, elapsed) = helper.close_stdin_and_wait();
	assert!(clean, "helper must exit cleanly on stdin EOF ({elapsed:?})");
	assert!(elapsed < Duration::from_secs(2));
}

#[test]
fn login_open_serves_tokenized_page_and_cancels_cleanly() {
	let dir = tempfile::tempdir().unwrap();
	let mut helper = Helper::spawn(
		&["--data-dir", dir.path().to_str().unwrap()],
		&[("VICORD_NO_BROWSER", "1")],
	);
	helper.send(&json!({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"}));
	let _ = helper.wait_for(|v| v["t"] == "status");
	helper.send(&json!({"t": "login_open"}));
	let opened = helper.wait_for(|v| v["t"] == "login" && v["state"] == "opened");
	let url = opened["url"].as_str().unwrap().to_owned();
	assert!(url.starts_with("http://127.0.0.1:"), "login url: {url}");
	// http://127.0.0.1:<port>/l/<32-hex-token>/
	let rest = url.trim_start_matches("http://");
	let (authority, path) = rest.split_once('/').unwrap();
	let path = format!("/{path}");
	let token = path.trim_matches('/').split('/').nth(1).unwrap().to_owned();
	assert_eq!(token.len(), 32);
	assert!(path.starts_with(&format!("/l/{token}")));

	fn http_get(authority: &str, path: &str) -> Option<String> {
		use std::io::{Read, Write};
		let mut stream = std::net::TcpStream::connect(authority).ok()?;
		stream
			.write_all(
				format!("GET {path} HTTP/1.1\r\nHost: {authority}\r\nConnection: close\r\n\r\n")
					.as_bytes(),
			)
			.ok()?;
		let mut body = String::new();
		stream.read_to_string(&mut body).ok()?;
		Some(body)
	}

	// The tokenized page is reachable without network access to Discord.
	let authority = authority.to_owned();
	let (path_clone, authority_clone) = (path.clone(), authority.clone());
	let response = std::thread::spawn(move || http_get(&authority_clone, &path_clone))
		.join()
		.unwrap()
		.expect("login page response");
	assert!(response.contains("200 OK"));
	assert!(response.contains("Vicord"));
	assert!(response.contains("Sign in to Discord"));
	assert!(response.contains("location.pathname"));
	// Without the session token nothing is served.
	let root = http_get(&authority, "/").unwrap();
	assert!(root.contains("404"));
	let wrong = http_get(&authority, "/l/deadbeef/state").unwrap();
	assert!(wrong.contains("404"));

	// login_open while the page is already open re-announces it (and would reopen the browser).
	helper.send(&json!({"t": "login_open"}));
	let again = helper.wait_for(|v| {
		v["t"] == "login" && (v["state"] == "waiting" || v["state"] == "opened" || v["state"] == "error")
	});
	assert_ne!(again["state"], "error");
	assert_eq!(again["url"], url);

	helper.send(&json!({"t": "login_cancel"}));
	let idle = helper.wait_for(|v| v["t"] == "login" && v["state"] == "idle");
	assert_eq!(idle["state"], "idle");
	// Cancel stops the page server: the port no longer accepts connections.
	std::thread::sleep(Duration::from_millis(80));
	assert!(std::net::TcpStream::connect_timeout(
		&authority.parse().unwrap(),
		Duration::from_millis(200)
	)
	.is_err());

	// Starting sign-in again opens a fresh page with a fresh token.
	helper.send(&json!({"t": "login_open"}));
	let reopened = helper.wait_for(|v| v["t"] == "login" && v["state"] == "opened");
	let new_url = reopened["url"].as_str().unwrap();
	assert!(new_url.starts_with("http://127.0.0.1:"));
	assert_ne!(new_url, url);
	helper.send(&json!({"t": "login_cancel"}));
	let _ = helper.wait_for(|v| v["t"] == "login" && v["state"] == "idle");

	// An invalid token is rejected quickly with a login error, without any network call.
	helper.send(&json!({"t": "token_set", "token": "short"}));
	let error = helper.wait_for(|v| v["t"] == "login" && v["state"] == "error");
	assert!(error["message"].as_str().unwrap().contains("token"));

	let (clean, elapsed) = helper.close_stdin_and_wait();
	assert!(clean, "helper must exit cleanly on stdin EOF ({elapsed:?})");
	assert!(elapsed < Duration::from_secs(2));
}

#[test]
fn demo_mode_exits_cleanly_on_eof_during_active_call() {
	let dir = tempfile::tempdir().unwrap();
	let mut helper = Helper::spawn(
		&["--demo", "--data-dir", dir.path().to_str().unwrap()],
		&[],
	);
	helper.send(&json!({"t": "hello", "proto": 1, "mod": "vicord", "version": "0.1.0"}));
	let _ = helper.wait_for(|v| v["t"] == "status" && v["state"] == "online");
	helper.send(&json!({"t": "open", "view": "channel", "id": "200000000000000001"}));
	let _ = helper.wait_for(|v| v["t"] == "channel");
	helper.send(&json!({"t": "call_start", "channel": "200000000000000001"}));
	let _ = helper.wait_for(|v| v["t"] == "call" && v["state"] == "ringing_out");
	let connected = helper.wait_for(|v| v["t"] == "call" && v["state"] == "connected");
	assert!(connected["started_at"].as_u64().unwrap() > 0);
	// Closing the pipe during an active call still exits cleanly and well within 2 s.
	let (clean, elapsed) = helper.close_stdin_and_wait();
	assert!(clean, "demo helper must exit cleanly during an active call ({elapsed:?})");
	assert!(elapsed < Duration::from_secs(2), "exit took {elapsed:?}");
}
