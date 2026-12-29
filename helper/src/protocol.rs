//! Framed bridge protocol between the native Vicord mod and this helper.
//!
//! Both directions: `[u32 payload_len LE][u8 kind][payload]` repeated. `kind 1` is a UTF-8 JSON
//! object, `kind 2` helper→mod voice PCM (f32 LE, 48 kHz mono), `kind 3` mod→helper mic PCM,
//! `kind 4` helper→mod image RGBA. See `specs/vicord/protocol.md`.
use serde_json::{Value, json};
use std::{
	io::{self, Read, Write},
	sync::mpsc,
};

pub const MAX_FRAME: usize = 512 * 1024;
pub const KIND_JSON: u8 = 1;
pub const KIND_VOICE: u8 = 2;
pub const KIND_MIC: u8 = 3;
pub const KIND_IMAGE: u8 = 4;
pub const PROTO_VERSION: u64 = 1;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Frame {
	pub kind: u8,
	pub payload: Vec<u8>,
}

/// Encode one frame as it appears on the pipe.
pub fn encode_frame(kind: u8, payload: &[u8]) -> Vec<u8> {
	let mut out = Vec::with_capacity(5 + payload.len());
	out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
	out.push(kind);
	out.extend_from_slice(payload);
	out
}

/// Read one frame. `Ok(None)` is a clean EOF at a frame boundary.
pub fn read_frame<R: Read>(r: &mut R) -> io::Result<Option<Frame>> {
	let mut header = [0u8; 5];
	let mut read = 0;
	while read < header.len() {
		match r.read(&mut header[read..])? {
			0 if read == 0 => return Ok(None),
			0 => {
				return Err(io::Error::new(
					io::ErrorKind::UnexpectedEof,
					"truncated frame header",
				));
			}
			n => read += n,
		}
	}
	let len = u32::from_le_bytes([header[0], header[1], header[2], header[3]]) as usize;
	let kind = header[4];
	if len > MAX_FRAME {
		return Err(io::Error::new(
			io::ErrorKind::InvalidData,
			"frame exceeds 512 KiB",
		));
	}
	let mut payload = vec![0u8; len];
	r.read_exact(&mut payload)?;
	Ok(Some(Frame { kind, payload }))
}

/// Serialised writer for helper→mod frames. Every frame is written whole, in order, by one
/// dedicated thread so concurrent producers never interleave bytes.
#[derive(Clone)]
pub struct Output {
	tx: mpsc::Sender<(u8, Vec<u8>)>,
}

impl Output {
	pub fn stdout() -> Self {
		let (tx, rx) = mpsc::channel::<(u8, Vec<u8>)>();
		std::thread::Builder::new()
			.name("vicord-out".into())
			.spawn(move || {
				let stdout = io::stdout();
				let mut out = io::BufWriter::new(stdout.lock());
				while let Ok((kind, payload)) = rx.recv() {
					if out.write_all(&encode_frame(kind, &payload)).is_err() {
						break;
					}
					if out.flush().is_err() {
						break;
					}
				}
			})
			.ok();
		Self { tx }
	}

	/// Output backed by an arbitrary writer thread sink, for tests.
	#[cfg(test)]
	pub fn sink() -> (Self, mpsc::Receiver<(u8, Vec<u8>)>) {
		let (tx, rx) = mpsc::channel();
		(Self { tx }, rx)
	}

	pub fn send_raw(&self, kind: u8, payload: Vec<u8>) {
		let _ = self.tx.send((kind, payload));
	}

	pub fn send_json(&self, value: &Value) {
		if let Ok(bytes) = serde_json::to_vec(value) {
			if bytes.len() > MAX_FRAME {
				eprintln!("vicord-helper: dropping oversized JSON frame ({} bytes)", bytes.len());
				return;
			}
			self.send_raw(KIND_JSON, bytes);
		}
	}

	/// Voice playback PCM: 48 kHz mono f32 little-endian.
	pub fn send_pcm(&self, samples: &[f32]) {
		let mut bytes = Vec::with_capacity(samples.len() * 4);
		for sample in samples {
			bytes.extend_from_slice(&sample.to_le_bytes());
		}
		self.send_raw(KIND_VOICE, bytes);
	}

	/// Image frame: `[u32 image_id][u16 width][u16 height][RGBA rows]`.
	pub fn send_image(&self, id: u32, width: u16, height: u16, rgba: &[u8]) {
		let expected = usize::from(width) * usize::from(height) * 4;
		if id == 0 || expected == 0 || rgba.len() != expected || 8 + expected > MAX_FRAME {
			return;
		}
		let mut payload = Vec::with_capacity(8 + rgba.len());
		payload.extend_from_slice(&id.to_le_bytes());
		payload.extend_from_slice(&width.to_le_bytes());
		payload.extend_from_slice(&height.to_le_bytes());
		payload.extend_from_slice(rgba);
		self.send_raw(KIND_IMAGE, payload);
	}
}

/// Decode a kind-4 image payload (used by tests).
pub fn decode_image_frame(payload: &[u8]) -> Option<(u32, u16, u16, &[u8])> {
	if payload.len() < 8 {
		return None;
	}
	let id = u32::from_le_bytes(payload[0..4].try_into().ok()?);
	let w = u16::from_le_bytes(payload[4..6].try_into().ok()?);
	let h = u16::from_le_bytes(payload[6..8].try_into().ok()?);
	let rgba = &payload[8..];
	if rgba.len() != usize::from(w) * usize::from(h) * 4 {
		return None;
	}
	Some((id, w, h, rgba))
}

pub fn hello_ok() -> Value {
	json!({"t": "hello_ok", "proto": PROTO_VERSION})
}

/// PCM decoder for kind-3 microphone frames (mod→helper): f32 LE 48 kHz mono.
pub fn decode_pcm(payload: &[u8]) -> Vec<f32> {
	payload
		.chunks_exact(4)
		.map(|b| f32::from_le_bytes([b[0], b[1], b[2], b[3]]))
		.filter(|s| s.is_finite())
		.collect()
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn framing_round_trip_preserves_kind_and_payload() {
		let mut pipe = Vec::new();
		let frames = [
			(KIND_JSON, br#"{"t":"hello","proto":1}"#.to_vec()),
			(KIND_MIC, vec![0u8; 3840]),
			(KIND_IMAGE, vec![7u8; 64]),
		];
		for (kind, payload) in &frames {
			pipe.extend_from_slice(&encode_frame(*kind, payload));
		}
		let mut cursor = io::Cursor::new(pipe);
		for (kind, payload) in &frames {
			let frame = read_frame(&mut cursor).unwrap().unwrap();
			assert_eq!(frame.kind, *kind);
			assert_eq!(&frame.payload, payload);
		}
		assert!(read_frame(&mut cursor).unwrap().is_none());
	}

	#[test]
	fn empty_pipe_is_clean_eof_and_truncated_header_is_an_error() {
		let mut empty = io::Cursor::new(Vec::new());
		assert!(read_frame(&mut empty).unwrap().is_none());
		let mut partial = io::Cursor::new(vec![1, 0, 0]);
		assert!(read_frame(&mut partial).is_err());
		let mut short_payload = io::Cursor::new(vec![10, 0, 0, 0, 1, 0x7b]);
		assert!(read_frame(&mut short_payload).is_err());
	}

	#[test]
	fn oversized_frames_are_rejected() {
		let mut pipe = Vec::new();
		pipe.extend_from_slice(&((MAX_FRAME as u32) + 1).to_le_bytes());
		pipe.push(KIND_JSON);
		let mut cursor = io::Cursor::new(pipe);
		assert!(read_frame(&mut cursor).is_err());
	}

	#[test]
	fn output_json_and_image_frames_are_decoded() {
		let (out, rx) = Output::sink();
		out.send_json(&hello_ok());
		let (kind, payload) = rx.recv().unwrap();
		assert_eq!(kind, KIND_JSON);
		let value: Value = serde_json::from_slice(&payload).unwrap();
		assert_eq!(value["t"], "hello_ok");
		assert_eq!(value["proto"], 1);

		let rgba = vec![0xAB; 4 * 4 * 4];
		out.send_image(9, 4, 4, &rgba);
		let (kind, payload) = rx.recv().unwrap();
		assert_eq!(kind, KIND_IMAGE);
		let (id, w, h, decoded) = decode_image_frame(&payload).unwrap();
		assert_eq!((id, w, h), (9, 4, 4));
		assert_eq!(decoded, rgba.as_slice());

		// Mismatched dimensions are dropped instead of sending a corrupt frame.
		out.send_image(3, 4, 4, &rgba[..10]);
		assert!(rx.try_recv().is_err());
	}

	#[test]
	fn image_frames_are_encoded_big_endian_free_little_endian_headers() {
		let (out, rx) = Output::sink();
		out.send_image(0x01020304, 2, 1, &[1, 2, 3, 4, 5, 6, 7, 8]);
		let (kind, payload) = rx.recv().unwrap();
		assert_eq!(kind, KIND_IMAGE);
		assert_eq!(payload[0..4], [4, 3, 2, 1]);
		assert_eq!(payload[4..6], [2, 0]);
		assert_eq!(payload[6..8], [1, 0]);
		assert_eq!(&payload[8..], &[1, 2, 3, 4, 5, 6, 7, 8]);
	}

	#[test]
	fn pcm_round_trips_f32_samples() {
		let (out, rx) = Output::sink();
		let samples = [0.0f32, 0.5, -0.25, 1.0];
		out.send_pcm(&samples);
		let (kind, payload) = rx.recv().unwrap();
		assert_eq!(kind, KIND_VOICE);
		assert_eq!(decode_pcm(&payload), samples);
		assert_eq!(payload.len(), 16);
	}
}
