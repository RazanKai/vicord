//! Tiny loopback HTTP login page served by the helper while the PC sign-in window is open.
//!
//! Bound to 127.0.0.1 on a random port, no external assets: it shows the QR code as inline SVG,
//! an email/password + 2FA form and a token field. Every route lives under a per-session random
//! `/l/<token>/` prefix (128-bit hex token); requests must carry a loopback `Host` header, any
//! `Origin` header must be this page's own loopback origin, and POSTs must be JSON. All state is
//! pulled by the page from `<prefix>/state`; submissions are posted as JSON to `<prefix>/api/*`
//! and handed to the login task over a channel. Discord tokens are never placed in URLs or logged.
use serde_json::{Value, json};
use std::{
	io::{Read, Write},
	net::{SocketAddr, TcpListener, TcpStream},
	sync::{
		Arc, Mutex,
		atomic::{AtomicBool, Ordering},
	},
	time::Duration,
};

#[derive(Clone, Debug, Default)]
pub struct PageState {
	pub status: String,
	pub qr_svg: String,
	pub qr_url: String,
	pub error: String,
	pub done: bool,
	pub busy: bool,
	pub mfa: bool,
	pub mfa_totp: bool,
	pub mfa_sms: bool,
	pub mfa_backup: bool,
	pub account: String,
}

impl PageState {
	pub fn to_json(&self) -> Value {
		json!({
			"status": self.status,
			"qr_svg": self.qr_svg,
			"qr_url": self.qr_url,
			"error": self.error,
			"done": self.done,
			"busy": self.busy,
			"mfa": self.mfa,
			"mfa_totp": self.mfa_totp,
			"mfa_sms": self.mfa_sms,
			"mfa_backup": self.mfa_backup,
			"account": self.account,
		})
	}
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PageRequest {
	Login { login: String, password: String },
	Mfa { method: String, code: String },
	Sms,
	Token { token: String },
	Cancel,
}

pub struct LoginPage {
	addr: SocketAddr,
	token: String,
	state: Arc<Mutex<PageState>>,
	shutdown: Arc<AtomicBool>,
	thread: Option<std::thread::JoinHandle<()>>,
}

/// Per-session random URL path token (128 bits, hex encoded).
fn session_token() -> String {
	let mut bytes = [0u8; 16];
	if getrandom::fill(&mut bytes).is_err() {
		// Extremely unlikely; fall back to time + pid entropy rather than an empty token.
		let nanos = std::time::SystemTime::now()
			.duration_since(std::time::UNIX_EPOCH)
			.unwrap_or_default()
			.as_nanos();
		let mixed = (nanos as u64) ^ ((std::process::id() as u64) << 32) ^ (nanos >> 64) as u64;
		bytes[..8].copy_from_slice(&mixed.to_le_bytes());
		bytes[8..].copy_from_slice(&mixed.rotate_left(29).to_le_bytes());
	}
	let mut out = String::with_capacity(32);
	for byte in bytes {
		use std::fmt::Write as _;
		let _ = write!(out, "{byte:02x}");
	}
	out
}

fn constant_time_eq(left: &str, right: &str) -> bool {
	let (left, right) = (left.as_bytes(), right.as_bytes());
	if left.len() != right.len() {
		return false;
	}
	let mut diff = 0u8;
	for (a, b) in left.iter().zip(right) {
		diff |= a ^ b;
	}
	diff == 0
}

impl LoginPage {
	/// Start the loopback server. Requests are delivered to `requests`.
	pub fn start(
		requests: tokio::sync::mpsc::UnboundedSender<PageRequest>,
	) -> std::io::Result<Self> {
		let listener = TcpListener::bind(("127.0.0.1", 0))?;
		let addr = listener.local_addr()?;
		listener.set_nonblocking(true)?;
		let state = Arc::new(Mutex::new(PageState::default()));
		let shutdown = Arc::new(AtomicBool::new(false));
		let token = session_token();
		let thread_state = state.clone();
		let thread_shutdown = shutdown.clone();
		let thread_token = token.clone();
		let thread = std::thread::Builder::new()
			.name("vicord-login-page".into())
			.spawn(move || {
				while !thread_shutdown.load(Ordering::Relaxed) {
					match listener.accept() {
						Ok((stream, _)) => {
							let _ = handle_connection(
								stream,
								addr,
								&thread_token,
								&thread_state,
								&requests,
							);
						}
						Err(error) if error.kind() == std::io::ErrorKind::WouldBlock => {
							std::thread::sleep(Duration::from_millis(40));
						}
						Err(_) => break,
					}
				}
			})?;
		Ok(Self {
			addr,
			token,
			state,
			shutdown,
			thread: Some(thread),
		})
	}

	/// The tokenized URL to open in the browser (`http://127.0.0.1:<port>/l/<token>/`).
	pub fn url(&self) -> String {
		format!("http://{}/l/{}/", self.addr, self.token)
	}

	pub fn update(&self, change: impl FnOnce(&mut PageState)) {
		if let Ok(mut state) = self.state.lock() {
			change(&mut state);
		}
	}

	pub fn stop(mut self) {
		self.shutdown.store(true, Ordering::Relaxed);
		if let Some(thread) = self.thread.take() {
			let _ = thread.join();
		}
	}
}

impl Drop for LoginPage {
	fn drop(&mut self) {
		self.shutdown.store(true, Ordering::Relaxed);
		if let Some(thread) = self.thread.take() {
			let _ = thread.join();
		}
	}
}

/// Render a QR code as a compact inline SVG (dark modules on white, 2-module quiet zone).
pub fn qr_svg(text: &str) -> Option<String> {
	let code = qrcodegen::QrCode::encode_text(text, qrcodegen::QrCodeEcc::Low).ok()?;
	let size = code.size();
	let border = 2;
	let total = size + border * 2;
	let mut path = String::new();
	for y in 0..size {
		for x in 0..size {
			if code.get_module(x, y) {
				use std::fmt::Write as _;
				let _ = write!(path, "M{},{}h1v1h-1z", x + border, y + border);
			}
		}
	}
	Some(format!(
		r##"<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {total} {total}" shape-rendering="crispEdges" role="img" aria-label="Discord login QR code"><rect width="{total}" height="{total}" fill="#ffffff"/><path d="{path}" fill="#111111"/></svg>"##
	))
}

fn is_loopback_host(host: &str, port: u16) -> bool {
	let host = host.trim().to_ascii_lowercase();
	host == format!("127.0.0.1:{port}") || host == format!("localhost:{port}")
}

fn is_loopback_origin(origin: &str, port: u16) -> bool {
	let origin = origin.trim().to_ascii_lowercase();
	origin == format!("http://127.0.0.1:{port}") || origin == format!("http://localhost:{port}")
}

/// Extract the route below `/l/<token>/`, or `None` when the prefix/token does not match.
fn route_under_token<'a>(path: &'a str, token: &str) -> Option<&'a str> {
	let rest = path.strip_prefix("/l/")?;
	let (candidate, route) = match rest.split_once('/') {
		Some((candidate, route)) => (candidate, route),
		None => (rest, ""),
	};
	if !constant_time_eq(candidate, token) {
		return None;
	}
	Some(route)
}

fn header_value<'a>(headers: &'a [(String, String)], name: &str) -> Option<&'a str> {
	headers
		.iter()
		.find(|(key, _)| key == name)
		.map(|(_, value)| value.as_str())
}

fn handle_connection(
	mut stream: TcpStream,
	addr: SocketAddr,
	token: &str,
	state: &Arc<Mutex<PageState>>,
	requests: &tokio::sync::mpsc::UnboundedSender<PageRequest>,
) -> std::io::Result<()> {
	let _ = stream.set_read_timeout(Some(Duration::from_secs(2)));
	let _ = stream.set_write_timeout(Some(Duration::from_secs(2)));
	let port = addr.port();
	let mut buffer = Vec::new();
	let mut chunk = [0u8; 4096];
	let header_end = loop {
		let read = stream.read(&mut chunk)?;
		if read == 0 {
			return Ok(());
		}
		buffer.extend_from_slice(&chunk[..read]);
		if buffer.len() > 64 * 1024 {
			return write_response(&mut stream, 413, "application/json", r#"{"ok":false}"#);
		}
		if let Some(position) = find(&buffer, b"\r\n\r\n") {
			break position + 4;
		}
	};
	let head = String::from_utf8_lossy(&buffer[..header_end]).to_string();
	let mut lines = head.split("\r\n");
	let request_line = lines.next().unwrap_or("");
	let mut parts = request_line.split_whitespace();
	let method = parts.next().unwrap_or("");
	let target = parts.next().unwrap_or("/");
	let path = target.split('?').next().unwrap_or("/");
	let mut headers: Vec<(String, String)> = Vec::new();
	for line in lines {
		if let Some((name, value)) = line.split_once(':') {
			headers.push((name.trim().to_ascii_lowercase(), value.trim().to_owned()));
		}
	}
	let content_length = header_value(&headers, "content-length")
		.and_then(|value| value.parse::<usize>().ok())
		.unwrap_or(0);
	if content_length > 16 * 1024 {
		return write_response(&mut stream, 413, "application/json", r#"{"ok":false}"#);
	}
	while buffer.len() < header_end + content_length {
		let read = stream.read(&mut chunk)?;
		if read == 0 {
			break;
		}
		buffer.extend_from_slice(&chunk[..read]);
	}
	let body = &buffer[header_end..buffer.len().min(header_end + content_length)];

	// DNS-rebinding / cross-origin guards: only accept requests addressed to our loopback
	// origin and reject any Origin header that is not this page's own origin.
	if !header_value(&headers, "host").is_some_and(|host| is_loopback_host(host, port)) {
		return write_json_status(
			&mut stream,
			403,
			json!({"ok": false, "error": "forbidden host"}),
		);
	}
	if let Some(origin) = header_value(&headers, "origin")
		&& !is_loopback_origin(origin, port)
	{
		return write_json_status(
			&mut stream,
			403,
			json!({"ok": false, "error": "forbidden origin"}),
		);
	}
	let Some(route) = route_under_token(path, token) else {
		return write_response(
			&mut stream,
			404,
			"application/json",
			r#"{"ok":false,"error":"not found"}"#,
		);
	};
	match (method, route) {
		("GET", "" | "/") => {
			write_response(&mut stream, 200, "text/html; charset=utf-8", LOGIN_HTML)
		}
		("GET", "state") => {
			let value = state
				.lock()
				.map(|state| state.to_json())
				.unwrap_or_else(|_| json!({}));
			write_response(
				&mut stream,
				200,
				"application/json",
				&serde_json::to_string(&value).unwrap_or_else(|_| "{}".into()),
			)
		}
		("POST", route) if route.starts_with("api/") => {
			let content_type = header_value(&headers, "content-type")
				.unwrap_or("")
				.split(';')
				.next()
				.unwrap_or("")
				.trim()
				.to_ascii_lowercase();
			if content_type != "application/json" {
				return write_json_status(
					&mut stream,
					415,
					json!({"ok": false, "error": "application/json required"}),
				);
			}
			let value: Value = if body.is_empty() {
				Value::Null
			} else {
				match serde_json::from_slice(body) {
					Ok(value @ Value::Object(_)) => value,
					_ => {
						return write_json_status(
							&mut stream,
							400,
							json!({"ok": false, "error": "invalid JSON body"}),
						);
					}
				}
			};
			match route {
				"api/login" => {
					let login = value["login"].as_str().unwrap_or("").trim().to_owned();
					let password = value["password"].as_str().unwrap_or("").to_owned();
					if login.is_empty() || password.is_empty() {
						return write_json(
							&mut stream,
							json!({"ok": false, "error": "Enter your email and password."}),
						);
					}
					let _ = requests.send(PageRequest::Login { login, password });
					write_json(&mut stream, json!({"ok": true}))
				}
				"api/mfa" => {
					let method = value["method"].as_str().unwrap_or("totp").to_owned();
					let code = value["code"].as_str().unwrap_or("").to_owned();
					if code.trim().is_empty() {
						return write_json(
							&mut stream,
							json!({"ok": false, "error": "Enter your 2FA code."}),
						);
					}
					let _ = requests.send(PageRequest::Mfa { method, code });
					write_json(&mut stream, json!({"ok": true}))
				}
				"api/sms" => {
					let _ = requests.send(PageRequest::Sms);
					write_json(&mut stream, json!({"ok": true}))
				}
				"api/token" => {
					let token = value["token"].as_str().unwrap_or("").trim().to_owned();
					if token.is_empty() {
						return write_json(
							&mut stream,
							json!({"ok": false, "error": "Paste a Discord session token."}),
						);
					}
					let _ = requests.send(PageRequest::Token { token });
					write_json(&mut stream, json!({"ok": true}))
				}
				"api/cancel" => {
					let _ = requests.send(PageRequest::Cancel);
					write_json(&mut stream, json!({"ok": true}))
				}
				_ => write_response(
					&mut stream,
					404,
					"application/json",
					r#"{"ok":false,"error":"not found"}"#,
				),
			}
		}
		_ => write_response(
			&mut stream,
			404,
			"application/json",
			r#"{"ok":false,"error":"not found"}"#,
		),
	}
}

fn find(haystack: &[u8], needle: &[u8]) -> Option<usize> {
	haystack.windows(needle.len()).position(|window| window == needle)
}

fn write_json(stream: &mut TcpStream, value: Value) -> std::io::Result<()> {
	write_json_status(stream, 200, value)
}

fn write_json_status(stream: &mut TcpStream, status: u16, value: Value) -> std::io::Result<()> {
	write_response(
		stream,
		status,
		"application/json",
		&serde_json::to_string(&value).unwrap_or_else(|_| "{}".into()),
	)
}

fn write_response(stream: &mut TcpStream, status: u16, content_type: &str, body: &str) -> std::io::Result<()> {
	let reason = match status {
		200 => "OK",
		400 => "Bad Request",
		403 => "Forbidden",
		404 => "Not Found",
		413 => "Payload Too Large",
		415 => "Unsupported Media Type",
		_ => "Error",
	};
	let head = format!(
		"HTTP/1.1 {status} {reason}\r\nContent-Type: {content_type}\r\nContent-Length: {}\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\n\r\n",
		body.len()
	);
	stream.write_all(head.as_bytes())?;
	stream.write_all(body.as_bytes())?;
	stream.flush()
}

const LOGIN_HTML: &str = r##"<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Vicord — Sign in to Discord</title>
<style>
:root{color-scheme:dark}
body{margin:0;background:#0b0b0e;color:#f2f3f5;font:15px system-ui,-apple-system,Segoe UI,sans-serif;display:flex;justify-content:center}
main{width:min(440px,92vw);padding:28px 0 40px}
h1{font-size:22px;margin:0 0 4px;color:#fff}
.sub{color:#b5bac1;margin:0 0 18px}
.card{background:#1e1f22;border-radius:12px;padding:18px;margin:0 0 16px}
h2{font-size:15px;margin:0 0 10px;color:#dbdee1}
label{display:block;font-size:12px;color:#b5bac1;margin:8px 0 4px}
input,select,textarea,button{font:inherit;box-sizing:border-box}
input,select,textarea{width:100%;background:#111214;border:1px solid #2b2d31;color:#f2f3f5;border-radius:8px;padding:9px 10px}
textarea{height:64px;resize:vertical}
button{background:#5865f2;color:#fff;border:0;border-radius:8px;padding:9px 14px;margin-top:10px;cursor:pointer;font-weight:600}
button.secondary{background:#2b2d31}
button:disabled{opacity:.5;cursor:default}
#qr{width:220px;height:220px;margin:0 auto 8px;background:#fff;border-radius:10px;display:none;padding:6px;box-sizing:border-box}
#qr svg{width:100%;height:100%;display:block}
#status{text-align:center;color:#dbdee1;min-height:20px;margin:6px 0}
#error{color:#f23f43;margin:8px 0 0;min-height:18px}
#account{color:#57f287;text-align:center;margin-top:8px}
.row{display:flex;gap:8px}
.row button{flex:1}
.hidden{display:none}
.note{font-size:12px;color:#949ba4;line-height:1.45}
#done{text-align:center;padding:24px 0}
#done .big{font-size:44px;color:#57f287}
</style></head><body><main>
<h1>Vicord</h1><p class="sub">Sign in to Discord on your PC</p>
<div class="card" id="done" style="display:none"><div class="big">✓</div><div id="doneText">Signed in. You can close this window and return to the game.</div></div>
<div id="live">
<div class="card">
<h2>Scan with the Discord app on your phone</h2>
<div id="qr"></div>
<div id="status">Preparing QR code…</div>
<div id="account"></div>
<p class="note">Open Discord on your phone → Settings → Scan QR Code. The code refreshes by itself when it expires.</p>
</div>
<div class="card hidden" id="mfaCard">
<h2>Two-factor authentication</h2>
<label for="mfaMethod">Method</label>
<select id="mfaMethod"><option value="totp">Authenticator app code</option><option value="sms">SMS code</option><option value="backup">Backup code</option></select>
<label for="mfaCode">Code</label>
<input id="mfaCode" autocomplete="one-time-code" inputmode="numeric">
<div class="row"><button id="mfaBtn">Verify</button><button class="secondary" id="smsBtn">Send SMS code</button></div>
</div>
<div class="card">
<h2>Or sign in with email and password</h2>
<label for="login">Email or phone number</label>
<input id="login" autocomplete="username">
<label for="password">Password</label>
<input id="password" type="password" autocomplete="current-password">
<button id="loginBtn">Sign in</button>
</div>
<div class="card">
<h2>Or paste a Discord token</h2>
<textarea id="token" spellcheck="false" autocomplete="off" placeholder="Session token"></textarea>
<button id="tokenBtn">Use token</button>
<p class="note">Discord may ask for a CAPTCHA or passkey on password sign-in. If so, scan the QR code with your phone instead, or paste a token from Discord's web client.</p>
</div>
<div id="error"></div>
<div class="row"><button class="secondary" id="cancelBtn">Cancel sign-in</button></div>
</div>
</main>
<script>
const $ = id => document.getElementById(id);
const TOKEN = location.pathname.split('/')[2] || '';
const BASE = '/l/' + TOKEN;
async function api(path, body) {
  try {
    const r = await fetch(BASE + path, {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(body||{})});
    const j = await r.json().catch(()=>({}));
    if (!r.ok && j.error) $('error').textContent = j.error;
  } catch (e) { $('error').textContent = 'Could not reach the Vicord helper.'; }
}
$('loginBtn').onclick = () => { $('error').textContent=''; api('/api/login', {login:$('login').value, password:$('password').value}); };
$('mfaBtn').onclick = () => { $('error').textContent=''; api('/api/mfa', {method:$('mfaMethod').value, code:$('mfaCode').value}); };
$('smsBtn').onclick = () => { $('error').textContent=''; api('/api/sms', {}); };
$('tokenBtn').onclick = () => { $('error').textContent=''; api('/api/token', {token:$('token').value}); };
$('cancelBtn').onclick = () => { api('/api/cancel', {}); };
async function refresh() {
  try {
    const r = await fetch(BASE + '/state', {cache:'no-store'});
    const s = await r.json();
    if (s.status) $('status').textContent = s.status;
    if (s.qr_svg) { if ($('qr').dataset.url !== s.qr_url || !$('qr').innerHTML) { $('qr').innerHTML = s.qr_svg; $('qr').dataset.url = s.qr_url || ''; } $('qr').style.display = 'block'; }
    $('account').textContent = s.account || '';
    if (s.error) $('error').textContent = s.error;
    const useSms = s.mfa && !s.mfa_totp && s.mfa_sms;
    if (s.mfa) { $('mfaCard').classList.remove('hidden'); $('mfaMethod').value = useSms ? 'sms' : (s.mfa_totp ? 'totp' : (s.mfa_sms ? 'sms' : 'backup')); }
    for (const opt of $('mfaMethod').options) { if (opt.value==='totp') opt.disabled = !s.mfa_totp; if (opt.value==='sms') opt.disabled = !s.mfa_sms; if (opt.value==='backup') opt.disabled = !s.mfa_backup; }
    $('smsBtn').style.display = s.mfa_sms ? '' : 'none';
    if (s.mfa && !s.mfa_totp && s.mfa_sms) $('mfaMethod').value = 'sms';
    for (const id of ['loginBtn','tokenBtn','cancelBtn','mfaBtn']) $(id).disabled = !!s.busy;
    if (s.done) { $('done').style.display = 'block'; $('live').style.display = 'none'; }
  } catch (e) {}
}
refresh(); setInterval(refresh, 700);
</script></body></html>"##;

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn qr_svg_renders_vector_modules() {
		let svg = qr_svg("https://discord.com/ra/abc").unwrap();
		assert!(svg.starts_with("<svg"));
		assert!(svg.contains("<path d=\"M"));
		assert!(svg.ends_with("</svg>"));
	}

	fn request(addr: SocketAddr, raw: &str) -> (u16, String) {
		let mut stream = TcpStream::connect(addr).unwrap();
		stream.write_all(raw.as_bytes()).unwrap();
		let mut response = String::new();
		stream.read_to_string(&mut response).unwrap();
		let status = response
			.split_whitespace()
			.nth(1)
			.and_then(|code| code.parse().ok())
			.unwrap_or(0);
		let body = response
			.split_once("\r\n\r\n")
			.map(|(_, body)| body.to_owned())
			.unwrap_or_default();
		(status, body)
	}

	fn token_of(page: &LoginPage) -> String {
		page.token.clone()
	}

	fn get(addr: SocketAddr, path: &str, host: &str) -> (u16, String) {
		request(
			addr,
			&format!("GET {path} HTTP/1.1\r\nHost: {host}\r\nConnection: close\r\n\r\n"),
		)
	}

	fn post_json(
		addr: SocketAddr,
		path: &str,
		host: &str,
		origin: Option<&str>,
		content_type: Option<&str>,
		payload: &str,
	) -> (u16, String) {
		let mut raw = format!("POST {path} HTTP/1.1\r\nHost: {host}\r\n");
		if let Some(origin) = origin {
			raw.push_str(&format!("Origin: {origin}\r\n"));
		}
		if let Some(content_type) = content_type {
			raw.push_str(&format!("Content-Type: {content_type}\r\n"));
		}
		raw.push_str(&format!(
			"Content-Length: {}\r\nConnection: close\r\n\r\n{payload}",
			payload.len()
		));
		request(addr, &raw)
	}

	#[test]
	fn login_page_requires_token_loopback_host_origin_and_json_posts() {
		let (tx, mut rx) = tokio::sync::mpsc::unbounded_channel();
		let page = LoginPage::start(tx).unwrap();
		let addr = page.addr;
		let port = addr.port();
		let token = token_of(&page);
		let host = format!("127.0.0.1:{port}");
		let local_origin = format!("http://127.0.0.1:{port}");
		let prefix = format!("/l/{token}");
		assert_eq!(page.url(), format!("http://{host}/l/{token}/"));
		assert_eq!(token.len(), 32);
		page.update(|state| {
			state.status = "Scan the QR code".into();
			state.qr_svg = qr_svg("https://discord.com/ra/test").unwrap();
		});

		// Missing or wrong token (and the bare root/API paths) reveal nothing.
		for (path, expected) in [
			("/", 404),
			("/state", 404),
			("/l/", 404),
			("/l/deadbeef/", 404),
			("/l/deadbeef/state", 404),
			("/api/login", 404),
		] {
			let (status, _) = get(addr, path, &host);
			assert_eq!(status, expected, "GET {path}");
		}

		// Tokenized page and state work with either accepted loopback Host spelling.
		let (status, body) = get(addr, &format!("{prefix}/"), &host);
		assert_eq!(status, 200);
		assert!(body.contains("Vicord"));
		assert!(body.contains("/l/"));
		assert!(body.contains("TOKEN"));
		let (status, body) = get(addr, &format!("{prefix}/state"), &format!("localhost:{port}"));
		assert_eq!(status, 200);
		let value: Value = serde_json::from_str(&body).unwrap();
		assert_eq!(value["status"], "Scan the QR code");
		assert!(value["qr_svg"].as_str().unwrap().contains("<svg"));

		// A foreign or missing Host header (DNS rebinding) is rejected even with the token.
		let (status, _) = get(addr, &format!("{prefix}/"), "evil.example:80");
		assert_eq!(status, 403);
		let (status, _) = get(addr, &format!("{prefix}/state"), &format!("127.0.0.1:{}", port + 1));
		assert_eq!(status, 403);
		let (status, _) = request(
			addr,
			&format!("GET {prefix}/ HTTP/1.1\r\nConnection: close\r\n\r\n"),
		);
		assert_eq!(status, 403);

		// A non-loopback Origin header is rejected; the page's own origin is accepted.
		let login_payload = r#"{"login":"user@example.com","password":"pw"}"#;
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			Some("http://evil.example"),
			Some("application/json"),
			login_payload,
		);
		assert_eq!(status, 403);
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			Some("null"),
			Some("application/json"),
			login_payload,
		);
		assert_eq!(status, 403);
		// POSTs must be JSON and carry the token.
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			Some(&local_origin),
			None,
			login_payload,
		);
		assert_eq!(status, 415);
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			Some(&local_origin),
			Some("text/plain"),
			login_payload,
		);
		assert_eq!(status, 415);
		let (status, _) = post_json(
			addr,
			"/l/deadbeef/api/login",
			&host,
			Some(&local_origin),
			Some("application/json"),
			login_payload,
		);
		assert_eq!(status, 404);
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			None,
			Some("application/json; charset=utf-8"),
			"{not json",
		);
		assert_eq!(status, 400);

		// Valid same-origin JSON POSTs with the token are delivered to the login task.
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/login"),
			&host,
			Some(&local_origin),
			Some("application/json"),
			login_payload,
		);
		assert_eq!(status, 200);
		assert_eq!(
			rx.try_recv().unwrap(),
			PageRequest::Login {
				login: "user@example.com".into(),
				password: "pw".into()
			}
		);

		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/mfa"),
			&host,
			None,
			Some("application/json"),
			r#"{"method":"totp","code":"123456"}"#,
		);
		assert_eq!(status, 200);
		assert_eq!(
			rx.try_recv().unwrap(),
			PageRequest::Mfa {
				method: "totp".into(),
				code: "123456".into()
			}
		);
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/token"),
			&host,
			Some(&local_origin),
			Some("application/json"),
			r#"{"token":"SECRET.TOKEN.VALUE"}"#,
		);
		assert_eq!(status, 200);
		assert_eq!(
			rx.try_recv().unwrap(),
			PageRequest::Token {
				token: "SECRET.TOKEN.VALUE".into()
			}
		);
		let (status, _) = post_json(
			addr,
			&format!("{prefix}/api/cancel"),
			&host,
			Some(&local_origin),
			Some("application/json"),
			"{}",
		);
		assert_eq!(status, 200);
		assert_eq!(rx.try_recv().unwrap(), PageRequest::Cancel);

		let (status, _) = get(addr, "/missing", &host);
		assert_eq!(status, 404);
		page.stop();
	}

	#[test]
	fn stopping_the_login_page_closes_the_listener() {
		let (tx, _rx) = tokio::sync::mpsc::unbounded_channel();
		let page = LoginPage::start(tx).unwrap();
		let addr = page.addr;
		let host = format!("127.0.0.1:{}", addr.port());
		let token = token_of(&page);
		assert_eq!(get(addr, &format!("/l/{token}/state"), &host).0, 200);
		page.stop();
		// Once stopped the port no longer accepts connections.
		std::thread::sleep(Duration::from_millis(20));
		assert!(TcpStream::connect_timeout(&addr, Duration::from_millis(200)).is_err());
	}
}
