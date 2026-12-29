//! Tiny loopback HTTP photo/GIF picker served by the helper while the PC attachment page is
//! open. Bound to 127.0.0.1 on a random port with a per-session random `/a/<token>/` prefix.
//! Requests must carry a loopback `Host`, any `Origin` must be this page's own loopback origin,
//! POSTs must be JSON and only `/a/<token>/api/send` accepts a bounded file upload body.
//! Self-contained HTML (no external assets) reads selected images via FileReader and posts
//! base64 payloads; the decoded files are handed to the controller over an mpsc channel.
use serde_json::{Value, json};
use std::{
	io::{Read, Write},
	net::{SocketAddr, TcpListener, TcpStream},
	sync::{
		Arc,
		atomic::{AtomicBool, Ordering},
	},
	time::Duration,
};

pub const MAX_FILES: usize = 10;
pub const MAX_FILE_BYTES: usize = 20 * 1024 * 1024;
pub const MAX_TOTAL_BYTES: usize = 40 * 1024 * 1024;
const MAX_BODY_BYTES: usize = 48 * 1024 * 1024;
const MAX_CAPTION_CHARS: usize = 2000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AttachFile {
	pub name: String,
	pub bytes: Vec<u8>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AttachRequest {
	pub caption: String,
	pub files: Vec<AttachFile>,
}

pub struct AttachPage {
	addr: SocketAddr,
	token: String,
	shutdown: Arc<AtomicBool>,
	thread: Option<std::thread::JoinHandle<()>>,
}

/// Per-session random URL path token (128 bits, hex encoded).
fn session_token() -> String {
	let mut bytes = [0u8; 16];
	if getrandom::fill(&mut bytes).is_err() {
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

fn escape_html(text: &str) -> String {
	let mut out = String::with_capacity(text.len());
	for ch in text.chars() {
		match ch {
			'&' => out.push_str("&amp;"),
			'<' => out.push_str("&lt;"),
			'>' => out.push_str("&gt;"),
			'"' => out.push_str("&quot;"),
			'\'' => out.push_str("&#39;"),
			_ => out.push(ch),
		}
	}
	out
}

impl AttachPage {
	/// Start the loopback picker server. Valid decoded submissions are delivered to `requests`.
	pub fn start(
		title: String,
		requests: std::sync::mpsc::Sender<AttachRequest>,
	) -> std::io::Result<Self> {
		let listener = TcpListener::bind(("127.0.0.1", 0))?;
		let addr = listener.local_addr()?;
		listener.set_nonblocking(true)?;
		let shutdown = Arc::new(AtomicBool::new(false));
		let token = session_token();
		let thread_shutdown = shutdown.clone();
		let thread_token = token.clone();
		let thread_title: String = title.chars().take(200).collect();
		let thread = std::thread::Builder::new()
			.name("vicord-attach-page".into())
			.spawn(move || {
				while !thread_shutdown.load(Ordering::Relaxed) {
					match listener.accept() {
						Ok((stream, _)) => {
							let _ = handle_connection(
								stream,
								addr,
								&thread_token,
								&thread_title,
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
			shutdown,
			thread: Some(thread),
		})
	}

	/// The tokenized URL to open in the browser (`http://127.0.0.1:<port>/a/<token>/`).
	pub fn url(&self) -> String {
		format!("http://{}/a/{}/", self.addr, self.token)
	}

	pub fn stop(mut self) {
		self.shutdown.store(true, Ordering::Relaxed);
		if let Some(thread) = self.thread.take() {
			let _ = thread.join();
		}
	}
}

impl Drop for AttachPage {
	fn drop(&mut self) {
		self.shutdown.store(true, Ordering::Relaxed);
		if let Some(thread) = self.thread.take() {
			let _ = thread.join();
		}
	}
}

fn is_loopback_host(host: &str, port: u16) -> bool {
	let host = host.trim().to_ascii_lowercase();
	host == format!("127.0.0.1:{port}") || host == format!("localhost:{port}")
}

fn is_loopback_origin(origin: &str, port: u16) -> bool {
	let origin = origin.trim().to_ascii_lowercase();
	origin == format!("http://127.0.0.1:{port}") || origin == format!("http://localhost:{port}")
}

/// Extract the route below `/a/<token>/`, or `None` when the prefix/token does not match.
fn route_under_token<'a>(path: &'a str, token: &str) -> Option<&'a str> {
	let rest = path.strip_prefix("/a/")?;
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

fn base64_value(byte: u8) -> Option<u8> {
	match byte {
		b'A'..=b'Z' => Some(byte - b'A'),
		b'a'..=b'z' => Some(byte - b'a' + 26),
		b'0'..=b'9' => Some(byte - b'0' + 52),
		b'+' => Some(62),
		b'/' => Some(63),
		_ => None,
	}
}

/// Minimal standard base64 decoder (RFC 4648 with padding); no extra dependencies.
pub(crate) fn decode_base64(input: &str) -> Option<Vec<u8>> {
	let bytes = input.as_bytes();
	if bytes.is_empty() {
		return Some(Vec::new());
	}
	if bytes.len() % 4 != 0 {
		return None;
	}
	let mut out = Vec::with_capacity(bytes.len() / 4 * 3);
	let mut index = 0;
	while index < bytes.len() {
		let a = base64_value(bytes[index])?;
		let b = base64_value(bytes[index + 1])?;
		let third = bytes[index + 2];
		let fourth = bytes[index + 3];
		let last = index + 4 == bytes.len();
		let (c, d, padding) = if third == b'=' {
			if fourth != b'=' || !last {
				return None;
			}
			(0u8, 0u8, 2u8)
		} else if fourth == b'=' {
			if !last {
				return None;
			}
			(base64_value(third)?, 0u8, 1u8)
		} else {
			(base64_value(third)?, base64_value(fourth)?, 0u8)
		};
		let bits = (u32::from(a) << 18)
			| (u32::from(b) << 12)
			| (u32::from(c) << 6)
			| u32::from(d);
		out.push((bits >> 16) as u8);
		if padding < 2 {
			out.push((bits >> 8) as u8);
		}
		if padding < 1 {
			out.push(bits as u8);
		}
		index += 4;
	}
	Some(out)
}

fn parse_send_request(body: &[u8]) -> Result<AttachRequest, &'static str> {
	let value: Value = serde_json::from_slice(body).map_err(|_| "Invalid request body.")?;
	parse_send_value(&value)
}

fn parse_send_value(value: &Value) -> Result<AttachRequest, &'static str> {
	if !value.is_object() {
		return Err("Invalid request body.");
	}
	let caption = match value.get("caption") {
		Some(Value::String(caption)) => caption.clone(),
		None | Some(Value::Null) => String::new(),
		_ => return Err("Caption is invalid."),
	};
	if caption.chars().count() > MAX_CAPTION_CHARS {
		return Err("Caption is too long (2000 characters max).");
	}
	let Some(items) = value.get("files").and_then(Value::as_array) else {
		return Err("Choose at least one image.");
	};
	if items.is_empty() {
		return Err("Choose at least one image.");
	}
	if items.len() > MAX_FILES {
		return Err("Choose up to 10 images.");
	}
	let max_b64_len = MAX_FILE_BYTES.div_ceil(3) * 4;
	let mut files = Vec::with_capacity(items.len());
	let mut total = 0usize;
	for item in items {
		let Some(object) = item.as_object() else {
			return Err("Invalid file entry.");
		};
		let name = object
			.get("name")
			.and_then(Value::as_str)
			.unwrap_or("image")
			.chars()
			.take(256)
			.collect::<String>();
		let Some(data) = object.get("data").and_then(Value::as_str) else {
			return Err("Invalid file data.");
		};
		if data.len() > max_b64_len {
			return Err("Each image must be 20 MB or smaller.");
		}
		let Some(bytes) = decode_base64(data) else {
			return Err("One of the images could not be read.");
		};
		if bytes.is_empty() {
			return Err("One of the images is empty.");
		}
		if bytes.len() > MAX_FILE_BYTES {
			return Err("Each image must be 20 MB or smaller.");
		}
		total = total.saturating_add(bytes.len());
		if total > MAX_TOTAL_BYTES {
			return Err("Images must total 40 MB or less.");
		}
		files.push(AttachFile { name, bytes });
	}
	Ok(AttachRequest { caption, files })
}

fn handle_connection(
	mut stream: TcpStream,
	addr: SocketAddr,
	token: &str,
	title: &str,
	requests: &std::sync::mpsc::Sender<AttachRequest>,
) -> std::io::Result<()> {
	let _ = stream.set_read_timeout(Some(Duration::from_secs(15)));
	let _ = stream.set_write_timeout(Some(Duration::from_secs(5)));
	let port = addr.port();
	let mut buffer = Vec::new();
	let mut chunk = [0u8; 8192];
	let header_end = loop {
		let read = stream.read(&mut chunk)?;
		if read == 0 {
			return Ok(());
		}
		buffer.extend_from_slice(&chunk[..read]);
		if buffer.len() > 64 * 1024 {
			return write_json_status(
				&mut stream,
				413,
				json!({"ok": false, "error": "Request headers are too large."}),
			);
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
	if content_length > MAX_BODY_BYTES || header_end.saturating_add(content_length) > 64 * 1024 + MAX_BODY_BYTES {
		return write_json_status(
			&mut stream,
			413,
			json!({"ok": false, "error": "Upload is too large."}),
		);
	}
	let body_target = header_end.saturating_add(content_length);
	while buffer.len() < body_target {
		let read = stream.read(&mut chunk)?;
		if read == 0 {
			break;
		}
		buffer.extend_from_slice(&chunk[..read]);
		if buffer.len() > 64 * 1024 + MAX_BODY_BYTES {
			return write_json_status(
				&mut stream,
				413,
				json!({"ok": false, "error": "Upload is too large."}),
			);
		}
	}
	let body = &buffer[header_end..buffer.len().min(body_target)];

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
		return write_json_status(
			&mut stream,
			404,
			json!({"ok": false, "error": "not found"}),
		);
	};
	match (method, route) {
		("GET", "" | "/") => {
			let html = attach_html(title);
			write_response(&mut stream, 200, "text/html; charset=utf-8", &html)
		}
		("POST", "api/send") => {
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
			match parse_send_value(&value) {
				Ok(request) => {
					if requests.send(request).is_err() {
						write_json_status(
							&mut stream,
							200,
							json!({"ok": false, "error": "The photo page was closed. Open it again from the game."}),
						)
					} else {
						write_json(&mut stream, json!({"ok": true}))
					}
				}
				Err(error) => write_json_status(
					&mut stream,
					200,
					json!({"ok": false, "error": error}),
				),
			}
		}
		_ => write_json_status(
			&mut stream,
			404,
			json!({"ok": false, "error": "not found"}),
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

fn write_response(
	stream: &mut TcpStream,
	status: u16,
	content_type: &str,
	body: &str,
) -> std::io::Result<()> {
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

fn attach_html(title: &str) -> String {
	let title = escape_html(title);
	format!(
		r##"<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Vicord — Send photos</title>
<style>
:root{{color-scheme:dark}}
body{{margin:0;background:#0b0b0e;color:#f2f3f5;font:15px system-ui,-apple-system,Segoe UI,sans-serif;display:flex;justify-content:center}}
main{{width:min(480px,92vw);padding:28px 0 40px}}
h1{{font-size:22px;margin:0 0 4px;color:#fff}}
.sub{{color:#b5bac1;margin:0 0 18px}}
.card{{background:#1e1f22;border-radius:12px;padding:18px;margin:0 0 16px}}
label{{display:block;font-size:12px;color:#b5bac1;margin:8px 0 4px}}
input,textarea,button{{font:inherit;box-sizing:border-box}}
input[type=file]{{width:100%;background:#111214;border:1px solid #2b2d31;color:#f2f3f5;border-radius:8px;padding:9px 10px}}
textarea{{width:100%;height:80px;resize:vertical;background:#111214;border:1px solid #2b2d31;color:#f2f3f5;border-radius:8px;padding:9px 10px}}
button{{background:#5865f2;color:#fff;border:0;border-radius:8px;padding:10px 16px;margin-top:12px;cursor:pointer;font-weight:600;width:100%}}
button:disabled{{opacity:.5;cursor:default}}
#status{{color:#f23f43;margin:10px 0 0;min-height:20px}}
#done{{text-align:center;padding:28px 0;display:none}}
#done .big{{font-size:44px;color:#57f287}}
.note{{font-size:12px;color:#949ba4;line-height:1.45;margin:10px 0 0}}
</style></head><body><main>
<h1>Send photos</h1><p class="sub">{title}</p>
<div class="card" id="formCard">
<form id="form">
<label for="files">Photos or GIFs (PNG, JPG, GIF, WebP · up to 10 files)</label>
<input id="files" name="files" type="file" multiple accept="image/png,image/jpeg,image/gif,image/webp">
<label for="caption">Caption (optional)</label>
<textarea id="caption" name="caption" maxlength="2000" placeholder="Add a caption…"></textarea>
<button id="send" type="submit">Send</button>
<div id="status"></div>
<p class="note">The images are sent to the conversation open in the game.</p>
</form>
</div>
<div class="card" id="done"><div class="big">✓</div><div>Sent! Check the game — you can close this tab.</div></div>
</main>
<script>
const $ = id => document.getElementById(id);
const TOKEN = (location.pathname.split('/')[2]) || '';
const BASE = '/a/' + TOKEN;
function readFile(file) {{
  return new Promise((resolve, reject) => {{
    const reader = new FileReader();
    reader.onload = () => {{
      const text = String(reader.result || '');
      const comma = text.indexOf(',');
      resolve(comma >= 0 ? text.slice(comma + 1) : text);
    }};
    reader.onerror = () => reject(new Error('Could not read a selected file.'));
    reader.readAsDataURL(file);
  }});
}}
$('form').addEventListener('submit', async (event) => {{
  event.preventDefault();
  $('status').textContent = '';
  const input = $('files');
  const selected = Array.from(input.files || []);
  if (!selected.length) {{
    $('status').textContent = 'Choose at least one image.';
    return;
  }}
  $('send').disabled = true;
  $('send').textContent = 'Sending…';
  try {{
    const files = [];
    for (const file of selected) {{
      files.push({{name: file.name, type: file.type, data: await readFile(file)}});
    }}
    const response = await fetch(BASE + '/api/send', {{
      method: 'POST',
      headers: {{'Content-Type': 'application/json'}},
      body: JSON.stringify({{caption: $('caption').value, files}}),
    }});
    const result = await response.json().catch(() => ({{}}));
    if (!response.ok || !result.ok) {{
      throw new Error(result.error || 'Could not send the photos.');
    }}
    $('formCard').style.display = 'none';
    $('done').style.display = 'block';
  }} catch (error) {{
    $('status').textContent = error && error.message ? error.message : 'Could not send the photos.';
    $('send').disabled = false;
    $('send').textContent = 'Send';
  }}
}});
</script></body></html>"##,
		title = title
	)
}

#[cfg(test)]
mod tests {
	use super::*;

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

	fn encode_base64(bytes: &[u8]) -> String {
		const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		let mut out = String::new();
		for chunk in bytes.chunks(3) {
			let b0 = chunk[0];
			let b1 = *chunk.get(1).unwrap_or(&0);
			let b2 = *chunk.get(2).unwrap_or(&0);
			out.push(TABLE[(b0 >> 2) as usize] as char);
			out.push(TABLE[(((b0 & 3) << 4) | (b1 >> 4)) as usize] as char);
			if chunk.len() > 1 {
				out.push(TABLE[(((b1 & 15) << 2) | (b2 >> 6)) as usize] as char);
			} else {
				out.push('=');
			}
			if chunk.len() > 2 {
				out.push(TABLE[(b2 & 63) as usize] as char);
			} else {
				out.push('=');
			}
		}
		out
	}

	#[test]
	fn base64_decoder_round_trips_and_rejects_bad_input() {
		for sample in [b"".as_slice(), b"a", b"ab", b"abc", b"abcd", &[0, 255, 1, 2, 3, 4, 5]] {
			let encoded = encode_base64(sample);
			assert_eq!(decode_base64(&encoded).unwrap(), sample);
		}
		for bad in ["A", "AB", "ABC", "!!!!", "QQ=A", "Q==="] {
			assert!(decode_base64(bad).is_none(), "{bad}");
		}
	}

	#[test]
	fn attach_page_requires_token_loopback_origin_and_json_and_decodes_files() {
		let (tx, rx) = std::sync::mpsc::channel();
		let page = AttachPage::start("Alex <test>".into(), tx).unwrap();
		let addr = page.addr;
		let port = addr.port();
		let token = page.token.clone();
		let host = format!("127.0.0.1:{port}");
		let local_origin = format!("http://127.0.0.1:{port}");
		let prefix = format!("/a/{token}");
		assert_eq!(page.url(), format!("http://{host}/a/{token}/"));
		assert_eq!(token.len(), 32);
		assert!(!page.url().contains("Alex"));

		// Missing/wrong token reveals nothing.
		for (path, expected) in [
			("/", 404),
			("/a/", 404),
			("/a/deadbeef/", 404),
			("/a/deadbeef/api/send", 404),
			("/api/send", 404),
		] {
			let (status, _) = get(addr, path, &host);
			assert_eq!(status, expected, "GET {path}");
		}

		// Page HTML is self-contained and has the expected form controls + wording.
		let (status, body) = get(addr, &format!("{prefix}/"), &host);
		assert_eq!(status, 200);
		assert!(body.contains("Send photos"));
		assert!(body.contains("Alex &lt;test&gt;"), "title escaped: {body}");
		assert!(body.contains(r#"type="file""#) && body.contains("multiple"));
		assert!(body.contains("image/png,image/jpeg,image/gif,image/webp"));
		assert!(body.contains("maxlength=\"2000\""));
		assert!(body.contains("type=\"submit\""));
		assert!(body.contains("Sent! Check the game — you can close this tab."));
		assert!(!body.contains("http://") && !body.contains("https://"), "no external assets");

		// Host/Origin guards.
		let (status, _) = get(addr, &format!("{prefix}/"), "evil.example:80");
		assert_eq!(status, 403);
		let (status, _) = get(addr, &format!("{prefix}/"), &format!("127.0.0.1:{}", port + 1));
		assert_eq!(status, 403);
		let payload = json!({
			"caption": "look at this",
			"files": [{"name": "cat.png", "type": "image/png", "data": encode_base64(b"\x89PNG\r\n\x1a\nhello")}]
		})
		.to_string();
		let send_path = format!("{prefix}/api/send");
		let (status, _) = post_json(
			addr,
			&send_path,
			&host,
			Some("http://evil.example"),
			Some("application/json"),
			&payload,
		);
		assert_eq!(status, 403);
		let (status, _) = post_json(addr, &send_path, &host, None, Some("text/plain"), &payload);
		assert_eq!(status, 415);
		let (status, _) = post_json(
			addr,
			"/a/deadbeef/api/send",
			&host,
			Some(&local_origin),
			Some("application/json"),
			&payload,
		);
		assert_eq!(status, 404);
		let (status, _) = post_json(
			addr,
			&send_path,
			&host,
			None,
			Some("application/json"),
			"{not json",
		);
		assert_eq!(status, 400);

		// Valid same-origin JSON send is decoded and delivered.
		let (status, body) = post_json(
			addr,
			&send_path,
			&host,
			Some(&local_origin),
			Some("application/json"),
			&payload,
		);
		assert_eq!(status, 200);
		let response: Value = serde_json::from_str(&body).unwrap();
		assert_eq!(response["ok"], true);
		let received = rx.try_recv().unwrap();
		assert_eq!(received.caption, "look at this");
		assert_eq!(received.files.len(), 1);
		assert_eq!(received.files[0].name, "cat.png");
		assert_eq!(received.files[0].bytes, b"\x89PNG\r\n\x1a\nhello");

		// Bad base64 and validation errors return ok:false.
		let bad = json!({"caption": "", "files": [{"name": "x.png", "data": "!!!"}]}).to_string();
		let (status, body) = post_json(
			addr,
			&send_path,
			&host,
			None,
			Some("application/json"),
			&bad,
		);
		assert_eq!(status, 200);
		let response: Value = serde_json::from_str(&body).unwrap();
		assert_eq!(response["ok"], false);
		assert!(response["error"].as_str().is_some());
		assert!(rx.try_recv().is_err());

		// Oversized Content-Length is rejected before reading the body.
		let mut raw = format!(
			"POST {send_path} HTTP/1.1\r\nHost: {host}\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: {}\r\n\r\n",
			MAX_BODY_BYTES + 1
		);
		// Avoid sending the declared body: write headers only, then read the early 413.
		let mut stream = TcpStream::connect(addr).unwrap();
		stream.write_all(raw.as_bytes()).unwrap();
		let mut response = String::new();
		let _ = stream.read_to_string(&mut response);
		assert!(response.contains("413"), "{response}");
		raw.clear();
		// Caption over 2000 chars is rejected.
		let long_caption = "x".repeat(2001);
		let long_payload = json!({
			"caption": long_caption,
			"files": [{"name": "a.png", "data": encode_base64(b"ok")}]
		})
		.to_string();
		let (status, body) = post_json(
			addr,
			&send_path,
			&host,
			None,
			Some("application/json"),
			&long_payload,
		);
		assert_eq!(status, 200);
		assert_eq!(serde_json::from_str::<Value>(&body).unwrap()["ok"], false);
		// Empty file list and too many files are rejected.
		for payload in [
			json!({"caption": "", "files": []}).to_string(),
			json!({"caption": "", "files": vec![json!({"name": "a.png", "data": "b2s="}); MAX_FILES + 1]}).to_string(),
			json!({"caption": "", "files": [{"name": "a.png", "data": ""}]}).to_string(),
		] {
			let (status, body) = post_json(
				addr,
				&send_path,
				&host,
				None,
				Some("application/json"),
				&payload,
			);
			assert_eq!(status, 200);
			assert_eq!(serde_json::from_str::<Value>(&body).unwrap()["ok"], false, "{payload}");
		}
		assert!(rx.try_recv().is_err());
		page.stop();
	}

	#[test]
	fn per_file_and_total_size_limits_are_enforced() {
		let too_big = vec![0u8; MAX_FILE_BYTES + 1];
		let body = json!({
			"caption": "",
			"files": [{"name": "big.png", "data": encode_base64(&too_big)}]
		})
		.to_string();
		let error = parse_send_request(body.as_bytes()).err().unwrap();
		assert!(error.contains("20 MB"));
		// Total over 40 MiB even if individual files pass (3 × 15 MiB).
		let fifteen = vec![1u8; 15 * 1024 * 1024];
		let body = json!({
			"caption": "",
			"files": [
				{"name": "a.png", "data": encode_base64(&fifteen)},
				{"name": "b.png", "data": encode_base64(&fifteen)},
				{"name": "c.png", "data": encode_base64(&fifteen)}
			]
		})
		.to_string();
		let error = parse_send_request(body.as_bytes()).err().unwrap();
		assert!(error.contains("40 MB"));
	}

	#[test]
	fn stopping_the_attach_page_closes_the_listener() {
		let (tx, _rx) = std::sync::mpsc::channel();
		let page = AttachPage::start("Alex".into(), tx).unwrap();
		let addr = page.addr;
		let host = format!("127.0.0.1:{}", addr.port());
		let token = page.token.clone();
		assert_eq!(get(addr, &format!("/a/{token}/"), &host).0, 200);
		page.stop();
		std::thread::sleep(Duration::from_millis(20));
		assert!(TcpStream::connect_timeout(&addr, Duration::from_millis(200)).is_err());
	}
}
