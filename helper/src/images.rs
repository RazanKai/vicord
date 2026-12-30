//! Avatar / server icon / chat media fetching, downscaling and bounded caching.
//!
//! The helper assigns a stable u32 id per CDN URL and sends a kind-4 RGBA frame (static) or a
//! kind-5 animation frame when a snapshot references an id that is not cached yet. Fetched
//! images are kept in a bounded LRU (64 MiB) and re-sent on `image_need`.
use futures_util::StreamExt;
use image::{AnimationDecoder, DynamicImage, ImageDecoder, imageops::FilterType};
use std::{
	collections::{HashMap, HashSet, VecDeque},
	sync::Arc,
};

pub const AVATAR_SIZE: u32 = 48;
pub const EMOJI_SIZE: u32 = 48;
pub const MAX_CACHE_BYTES: usize = 64 * 1024 * 1024;
const MAX_AVATAR_DOWNLOAD_BYTES: usize = 4 * 1024 * 1024;
const MAX_MEDIA_DOWNLOAD_BYTES: usize = 24 * 1024 * 1024;
pub const MEDIA_STATIC_MAX_SIDE: u32 = 352;
pub const MEDIA_ANIM_MAX_SIDE: u32 = 160;
pub const MEDIA_MAX_FRAMES: usize = 24;
const MEDIA_MAX_URL_LEN: usize = 2048;
const MEDIA_DECODE_MAX_DIMENSION: u32 = 4096;

/// Hosts allowed for inline chat media (attachments, embeds and provider GIFs).
const MEDIA_HOSTS: &[&str] = &[
	"cdn.discordapp.com",
	"media.discordapp.net",
	"images-ext-1.discordapp.net",
	"images-ext-2.discordapp.net",
	"media.tenor.com",
	"c.tenor.com",
	"media1.tenor.com",
	"static.klipy.com",
	"static1.klipy.com",
	"static2.klipy.com",
	"media.giphy.com",
	"media0.giphy.com",
	"media1.giphy.com",
	"media2.giphy.com",
	"media3.giphy.com",
	"media4.giphy.com",
	"i.giphy.com",
];

pub fn avatar_url(user_id: model::Id, hash: &str) -> Option<String> {
	valid_hash(hash).then(|| {
		format!(
			"https://cdn.discordapp.com/avatars/{}/{hash}.png?size=64",
			user_id.0
		)
	})
}

pub fn guild_icon_url(guild_id: model::Id, hash: &str) -> Option<String> {
	valid_hash(hash).then(|| {
		format!(
			"https://cdn.discordapp.com/icons/{}/{hash}.png?size=64",
			guild_id.0
		)
	})
}

pub fn group_icon_url(channel_id: model::Id, hash: &str) -> Option<String> {
	valid_hash(hash).then(|| {
		format!(
			"https://cdn.discordapp.com/channel-icons/{}/{hash}.png?size=64",
			channel_id.0
		)
	})
}

/// Discord CDN URL for a server custom emoji (48 px, first frame for animated `.gif`).
pub fn custom_emoji_url(id: model::Id, animated: bool) -> Option<String> {
	if id.0 == 0 {
		return None;
	}
	let extension = if animated { "gif" } else { "png" };
	let url = format!(
		"https://cdn.discordapp.com/emojis/{}.{extension}?size={EMOJI_SIZE}",
		id.0
	);
	valid_media_url(&url).then_some(url)
}

fn valid_hash(hash: &str) -> bool {
	!hash.is_empty()
		&& hash.len() <= 128
		&& hash
			.bytes()
			.all(|b| b.is_ascii_alphanumeric() || b == b'_')
}

/// Whether `url` is an allowed HTTPS chat media URL (Discord CDN or provider GIF host).
/// Query strings stay part of the stored address (signed attachment URLs).
pub fn valid_media_url(url: &str) -> bool {
	if url.is_empty()
		|| url.len() > MEDIA_MAX_URL_LEN
		|| url
			.chars()
			.any(|c| c.is_control() || c.is_whitespace() || c == '\\')
	{
		return false;
	}
	let Ok(parsed) = url::Url::parse(url) else {
		return false;
	};
	if parsed.scheme() != "https"
		|| !parsed.username().is_empty()
		|| parsed.password().is_some()
		|| !matches!(parsed.port(), None | Some(443))
	{
		return false;
	}
	let Some(host) = parsed.host_str() else {
		return false;
	};
	let host = host.to_ascii_lowercase();
	MEDIA_HOSTS.contains(&host.as_str())
}

/// Downscale any decoded image to `size`×`size` RGBA8.
pub fn resize_rgba(image: &DynamicImage, size: u32) -> Vec<u8> {
	image
		.resize_exact(size, size, FilterType::Triangle)
		.to_rgba8()
		.into_raw()
}

/// Target dimensions preserving aspect ratio within `max_side`, never upscaling and at least 1px.
pub fn scaled_dims(width: u32, height: u32, max_side: u32) -> (u32, u32) {
	let width = width.max(1);
	let height = height.max(1);
	let longest = width.max(height);
	if longest <= max_side {
		return (width, height);
	}
	let scale = f64::from(max_side) / f64::from(longest);
	let scaled_w = ((f64::from(width) * scale).round() as u32).max(1);
	let scaled_h = ((f64::from(height) * scale).round() as u32).max(1);
	(scaled_w.min(max_side), scaled_h.min(max_side))
}

/// Predicted display dimensions for a media URL before fetch.
fn predicted_media_dims(orig_w: u32, orig_h: u32, animated_hint: bool) -> (u32, u32) {
	let max_side = if animated_hint {
		MEDIA_ANIM_MAX_SIDE
	} else {
		MEDIA_STATIC_MAX_SIDE
	};
	if orig_w == 0 || orig_h == 0 {
		if animated_hint {
			(160, 120)
		} else {
			(352, 264)
		}
	} else {
		scaled_dims(orig_w, orig_h, max_side)
	}
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct MediaFrameInfo {
	pub id: u32,
	pub width: u32,
	pub height: u32,
	pub animated: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum JobMode {
	Avatar,
	Media {
		animated_hint: bool,
	},
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Job {
	pub url: String,
	pub mode: JobMode,
}

pub struct ImageResult {
	pub url: String,
	pub width: u16,
	pub height: u16,
	pub rgba: Vec<u8>,
}

pub struct AnimationResult {
	pub url: String,
	pub width: u16,
	pub height: u16,
	pub durations: Vec<u16>,
	pub frames_rgba: Vec<u8>,
}

pub enum MediaResult {
	Static(ImageResult),
	Animation(AnimationResult),
}

/// A cached frame returned for an explicit mod `image_need` request.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Resend {
	Static {
		id: u32,
		width: u16,
		height: u16,
		rgba: Vec<u8>,
	},
	Animation {
		id: u32,
		width: u16,
		height: u16,
		durations: Vec<u16>,
		frames_rgba: Vec<u8>,
	},
}

async fn fetch_bytes(
	client: &wreq::Client,
	url: &str,
	max_bytes: usize,
) -> Result<Vec<u8>, String> {
	let request = client_core::fingerprint::discord_request(client.get(url), url);
	let response = request
		.send()
		.await
		.map_err(|_| "image request failed".to_owned())?;
	if !response.status().is_success() {
		return Err(format!("image HTTP {}", response.status().as_u16()));
	}
	if response
		.content_length()
		.is_some_and(|length| length > max_bytes as u64)
	{
		return Err("image too large".into());
	}
	let mut stream = response.bytes_stream();
	let mut bytes = Vec::new();
	while let Some(chunk) = stream.next().await {
		let chunk = chunk.map_err(|_| "image read failed".to_owned())?;
		if bytes.len().saturating_add(chunk.len()) > max_bytes {
			return Err("image too large".into());
		}
		bytes.extend_from_slice(&chunk);
	}
	Ok(bytes)
}

/// Download and downscale one CDN avatar/icon. Avatars and icons are square and become 48×48.
pub async fn fetch_image(
	client: &wreq::Client,
	url: &str,
	size: u32,
) -> Result<ImageResult, String> {
	if !url.starts_with("https://cdn.discordapp.com/") || !valid_media_url(url) {
		return Err("unsupported image host".into());
	}
	let bytes = fetch_bytes(client, url, MAX_AVATAR_DOWNLOAD_BYTES).await?;
	let decoded = image::load_from_memory(&bytes).map_err(|_| "image decode failed".to_owned())?;
	let rgba = resize_rgba(&decoded, size);
	Ok(ImageResult {
		url: url.to_owned(),
		width: size as u16,
		height: size as u16,
		rgba,
	})
}

fn url_path_lower(url: &str) -> String {
	url.split(['?', '#'])
		.next()
		.unwrap_or(url)
		.to_ascii_lowercase()
}

fn url_looks_gif(url: &str) -> bool {
	url_path_lower(url).ends_with(".gif")
}

fn raw_delay_ms(frame: &image::Frame) -> u32 {
	let (numer, denom) = frame.delay().numer_denom_ms();
	if denom == 0 {
		0
	} else {
		(u64::from(numer) / u64::from(denom)) as u32
	}
}

fn clamp_delay_ms(ms: u32) -> u16 {
	let ms = if ms == 0 { 100 } else { ms };
	ms.clamp(20, 2000) as u16
}

fn resize_rgba_frame(buffer: image::RgbaImage, width: u32, height: u32) -> Vec<u8> {
	if buffer.width() == width && buffer.height() == height {
		return buffer.into_raw();
	}
	image::imageops::resize(&buffer, width, height, FilterType::Triangle).into_raw()
}

fn decode_animation_frames(
	url: &str,
	frames: Vec<image::Frame>,
) -> Result<MediaResult, String> {
	let Some(first) = frames.first() else {
		return Err("empty animation".into());
	};
	let source_w = first.buffer().width();
	let source_h = first.buffer().height();
	if source_w == 0 || source_h == 0 {
		return Err("empty animation frame".into());
	}
	let (width, height) = scaled_dims(source_w, source_h, MEDIA_ANIM_MAX_SIDE);
	let total = frames.len();
	if total == 0 {
		return Err("empty animation".into());
	}
	let kept = total.min(MEDIA_MAX_FRAMES);
	let mut durations = Vec::with_capacity(kept);
	let mut frames_rgba = Vec::with_capacity(
		kept * usize::try_from(width).unwrap_or(0) * usize::try_from(height).unwrap_or(0) * 4,
	);
	if total <= MEDIA_MAX_FRAMES {
		for frame in frames {
			let delay = clamp_delay_ms(raw_delay_ms(&frame));
			durations.push(delay);
			let resized = resize_rgba_frame(frame.into_buffer(), width, height);
			frames_rgba.extend_from_slice(&resized);
		}
	} else {
		// Keep 24 evenly spaced frames; fold every skipped frame's delay into the kept frame
		// whose bucket starts at that representative frame.
		for bucket in 0..kept {
			let start = bucket * total / kept;
			let end = (bucket + 1) * total / kept;
			let mut delay_sum = 0u32;
			for frame in &frames[start..end] {
				delay_sum = delay_sum.saturating_add(u32::from(clamp_delay_ms(raw_delay_ms(frame))));
			}
			durations.push(delay_sum.clamp(20, 2000) as u16);
			let resized = resize_rgba_frame(frames[start].buffer().clone(), width, height);
			frames_rgba.extend_from_slice(&resized);
		}
	}
	let width = width as u16;
	let height = height as u16;
	let frames_total = usize::from(width) * usize::from(height) * 4;
	let payload_len = 12usize
		.saturating_add(durations.len() * 2)
		.saturating_add(frames_total.saturating_mul(durations.len()));
	if payload_len > crate::protocol::MAX_FRAME
		|| frames_rgba.len() != frames_total.saturating_mul(durations.len())
	{
		return Err("animation too large".into());
	}
	Ok(MediaResult::Animation(AnimationResult {
		url: url.to_owned(),
		width,
		height,
		durations,
		frames_rgba,
	}))
}

/// Decode downloaded media bytes into either a static RGBA image or an animated GIF/WebP
/// frame set.
pub fn decode_media_bytes(
	url: &str,
	bytes: &[u8],
	animated_hint: bool,
) -> Result<MediaResult, String> {
	let gif_magic = bytes.starts_with(b"GIF87a") || bytes.starts_with(b"GIF89a");
	if gif_magic || url_looks_gif(url) {
		if let Ok(mut decoder) =
			image::codecs::gif::GifDecoder::new(std::io::Cursor::new(bytes))
		{
			let mut limits = image::Limits::default();
			limits.max_image_width = Some(MEDIA_DECODE_MAX_DIMENSION);
			limits.max_image_height = Some(MEDIA_DECODE_MAX_DIMENSION);
			limits.max_alloc = Some(256 * 1024 * 1024);
			if decoder.set_limits(limits).is_ok() {
				if let Ok(frames) = decoder.into_frames().collect_frames() {
					if frames.len() > 1 {
						return decode_animation_frames(url, frames);
					}
				}
			}
		}
	}
	// Klipy/Tenor GIF-picker embeds often serve the animated clip as WebP. Decode multi-frame
	// animated WebP through the same bounded animation path as GIFs.
	let webp_magic = bytes.len() >= 12 && &bytes[0..4] == b"RIFF" && &bytes[8..12] == b"WEBP";
	let webp_url = url
		.split(['?', '#'])
		.next()
		.is_some_and(|path| path.to_ascii_lowercase().ends_with(".webp"));
	if webp_magic || webp_url {
		if let Ok(decoder) = image::codecs::webp::WebPDecoder::new(std::io::Cursor::new(bytes)) {
			let (dw, dh) = decoder.dimensions();
			let pixels = u64::from(dw).saturating_mul(u64::from(dh));
			if dw > 0
				&& dh > 0
				&& dw <= MEDIA_DECODE_MAX_DIMENSION
				&& dh <= MEDIA_DECODE_MAX_DIMENSION
				&& pixels <= 16_000_000
			{
				if let Ok(frames) = decoder.into_frames().collect_frames() {
					if frames.len() > 1 {
						return decode_animation_frames(url, frames);
					}
				}
			}
		}
	}
	let mut reader = image::ImageReader::new(std::io::Cursor::new(bytes))
		.with_guessed_format()
		.map_err(|_| "image decode failed".to_owned())?;
	let mut limits = image::Limits::default();
	limits.max_image_width = Some(MEDIA_DECODE_MAX_DIMENSION);
	limits.max_image_height = Some(MEDIA_DECODE_MAX_DIMENSION);
	limits.max_alloc = Some(256 * 1024 * 1024);
	reader.limits(limits);
	let decoded = reader
		.decode()
		.map_err(|_| "image decode failed".to_owned())?;
	let max_side = if animated_hint {
		MEDIA_ANIM_MAX_SIDE
	} else {
		MEDIA_STATIC_MAX_SIDE
	};
	let (width, height) = scaled_dims(decoded.width(), decoded.height(), max_side);
	let rgba = decoded
		.resize_exact(width, height, FilterType::Triangle)
		.to_rgba8()
		.into_raw();
	Ok(MediaResult::Static(ImageResult {
		url: url.to_owned(),
		width: width as u16,
		height: height as u16,
		rgba,
	}))
}

/// Download and decode one chat media URL. Multi-frame GIFs become animations (max side 160,
/// at most 24 frames); everything else becomes a static image (max side 352, or 160 when the
/// URL was hinted as animated).
pub async fn fetch_media(
	client: &wreq::Client,
	url: &str,
	animated_hint: bool,
) -> Result<MediaResult, String> {
	if !valid_media_url(url) {
		return Err("unsupported image host".into());
	}
	let bytes = fetch_bytes(client, url, MAX_MEDIA_DOWNLOAD_BYTES).await?;
	decode_media_bytes(url, &bytes, animated_hint)
}

/// Spawn the image fetch worker on the tokio runtime. Jobs are avatar or media requests;
/// completed images/animations come back through `results`.
pub fn spawn_worker(
	runtime: &tokio::runtime::Handle,
	mut jobs: tokio::sync::mpsc::UnboundedReceiver<Job>,
	results: tokio::sync::mpsc::UnboundedSender<MediaResult>,
) {
	runtime.spawn(async move {
		let client = client_core::fingerprint::client_builder().build().ok();
		while let Some(job) = jobs.recv().await {
			let Some(client) = client.as_ref() else {
				continue;
			};
			let result = match job.mode {
				JobMode::Avatar => fetch_image(client, &job.url, AVATAR_SIZE)
					.await
					.map(MediaResult::Static),
				JobMode::Media { animated_hint } => {
					fetch_media(client, &job.url, animated_hint).await
				}
			};
			if let Ok(result) = result {
				let _ = results.send(result);
			}
		}
	});
}

struct Entry {
	url: String,
	mode: JobMode,
}

#[derive(Clone)]
struct StaticFrame {
	width: u16,
	height: u16,
	rgba: Vec<u8>,
}

#[derive(Clone)]
struct AnimationFrame {
	width: u16,
	height: u16,
	durations: Vec<u16>,
	frames_rgba: Vec<u8>,
}

struct Inner {
	next_id: u32,
	avatar_keys: HashMap<String, u32>,
	media_keys: HashMap<String, u32>,
	by_id: HashMap<u32, Entry>,
	frames: HashMap<u32, StaticFrame>,
	animations: HashMap<u32, AnimationFrame>,
	lru: VecDeque<u32>,
	cache_bytes: usize,
	requested: HashSet<u32>,
	jobs: tokio::sync::mpsc::UnboundedSender<Job>,
	cap: usize,
}

impl Inner {
	fn is_cached(&self, id: u32) -> bool {
		self.frames.contains_key(&id) || self.animations.contains_key(&id)
	}

	fn allocate(&mut self) -> u32 {
		let id = self.next_id;
		self.next_id = self.next_id.wrapping_add(1).max(1);
		id
	}

	fn remove_cached(&mut self, id: u32) -> usize {
		let mut removed = 0;
		if let Some(old) = self.frames.remove(&id) {
			removed += old.rgba.len();
		}
		if let Some(old) = self.animations.remove(&id) {
			removed += old.frames_rgba.len();
		}
		self.cache_bytes = self.cache_bytes.saturating_sub(removed);
		self.lru.retain(|entry| *entry != id);
		removed
	}

	fn insert_lru(&mut self, id: u32) {
		self.lru.push_back(id);
		while self.cache_bytes > self.cap {
			let Some(oldest) = self.lru.pop_front() else {
				break;
			};
			let removed = self.remove_cached(oldest);
			if removed == 0 && !self.lru.contains(&oldest) {
				continue;
			}
		}
	}

	fn pick_id_for_url(&self, url: &str, media_only: bool) -> Option<u32> {
		let mut candidates = Vec::with_capacity(2);
		if let Some(id) = self.media_keys.get(url) {
			candidates.push(*id);
		}
		if !media_only {
			if let Some(id) = self.avatar_keys.get(url) {
				candidates.push(*id);
			}
		}
		for candidate in &candidates {
			if self.requested.contains(candidate) && !self.is_cached(*candidate) {
				return Some(*candidate);
			}
		}
		candidates.first().copied()
	}
}

/// Controller-side image id registry and LRU cache. Cloning shares the same store.
#[derive(Clone)]
pub struct Registry {
	inner: Arc<std::sync::Mutex<Inner>>,
}

impl Registry {
	pub fn new(jobs: tokio::sync::mpsc::UnboundedSender<Job>) -> Self {
		Self::with_cap(jobs, MAX_CACHE_BYTES)
	}

	pub fn with_cap(jobs: tokio::sync::mpsc::UnboundedSender<Job>, cap: usize) -> Self {
		Self {
			inner: Arc::new(std::sync::Mutex::new(Inner {
				next_id: 1,
				avatar_keys: HashMap::new(),
				media_keys: HashMap::new(),
				by_id: HashMap::new(),
				frames: HashMap::new(),
				animations: HashMap::new(),
				lru: VecDeque::new(),
				cache_bytes: 0,
				requested: HashSet::new(),
				jobs,
				cap,
			})),
		}
	}

	/// Stable avatar/icon image id for a URL (0 = no image). Requests a fetch the first time an
	/// id is used.
	pub fn id_for(&self, url: Option<String>) -> u32 {
		let Some(url) = url else {
			return 0;
		};
		let Ok(mut inner) = self.inner.lock() else {
			return 0;
		};
		let id = if let Some(id) = inner.avatar_keys.get(&url) {
			*id
		} else {
			let id = inner.allocate();
			inner.avatar_keys.insert(url.clone(), id);
			inner.by_id.insert(
				id,
				Entry {
					url: url.clone(),
					mode: JobMode::Avatar,
				},
			);
			id
		};
		if !inner.is_cached(id) && inner.requested.insert(id) {
			let _ = inner.jobs.send(Job {
				url,
				mode: JobMode::Avatar,
			});
		}
		id
	}

	/// Stable helper image id for a server custom emoji, reserved lazily without sending a
	/// fetch job. Projecting a server catalog of up to 1000 emojis therefore costs no network
	/// work; the UI triggers the 48 px fetch (first frame for animated `.gif`) via
	/// `image_need` and [`Self::resend`]. Invalid/zero ids return 0.
	pub fn emoji_id_lazy(&self, id: model::Id, animated: bool) -> u32 {
		let Some(url) = custom_emoji_url(id, animated) else {
			return 0;
		};
		let Ok(mut inner) = self.inner.lock() else {
			return 0;
		};
		if let Some(existing) = inner.avatar_keys.get(&url) {
			return *existing;
		}
		let id = inner.allocate();
		inner.avatar_keys.insert(url.clone(), id);
		inner.by_id.insert(
			id,
			Entry {
				url,
				// Custom emojis are square 48 px frames, same as avatars; `fetch_image` decodes
				// the first frame of an animated GIF to static RGBA (kind 4).
				mode: JobMode::Avatar,
			},
		);
		id
	}

	/// Stable media id and predicted display dimensions for a chat media URL. Invalid URLs
	/// return id 0. Requests a fetch once per URL until cached.
	pub fn media_id(
		&self,
		url: &str,
		orig_w: u32,
		orig_h: u32,
		animated_hint: bool,
	) -> MediaFrameInfo {
		if !valid_media_url(url) {
			return MediaFrameInfo {
				id: 0,
				width: 0,
				height: 0,
				animated: false,
			};
		}
		let (width, height) = predicted_media_dims(orig_w, orig_h, animated_hint);
		let key = url.to_owned();
		let Ok(mut inner) = self.inner.lock() else {
			return MediaFrameInfo {
				id: 0,
				width: 0,
				height: 0,
				animated: false,
			};
		};
		let id = if let Some(id) = inner.media_keys.get(&key) {
			*id
		} else {
			let id = inner.allocate();
			inner.media_keys.insert(key, id);
			inner.by_id.insert(
				id,
				Entry {
					url: url.to_owned(),
					mode: JobMode::Media { animated_hint },
				},
			);
			id
		};
		let cached_animation = inner.animations.contains_key(&id);
		if !inner.is_cached(id) && inner.requested.insert(id) {
			let _ = inner.jobs.send(Job {
				url: url.to_owned(),
				mode: JobMode::Media { animated_hint },
			});
		}
		MediaFrameInfo {
			id,
			width,
			height,
			animated: animated_hint || cached_animation,
		}
	}

	/// Store a fetched static image; returns the frame to send to the mod if the id is still
	/// known.
	pub fn store_static(
		&self,
		result: ImageResult,
	) -> Option<(u32, u16, u16, Vec<u8>)> {
		let Ok(mut inner) = self.inner.lock() else {
			return None;
		};
		let id = inner.pick_id_for_url(&result.url, false)?;
		inner.requested.remove(&id);
		let expected = usize::from(result.width) * usize::from(result.height) * 4;
		if result.width == 0 || result.height == 0 || result.rgba.len() != expected {
			return None;
		}
		inner.remove_cached(id);
		inner.cache_bytes = inner.cache_bytes.saturating_add(result.rgba.len());
		inner.frames.insert(
			id,
			StaticFrame {
				width: result.width,
				height: result.height,
				rgba: result.rgba.clone(),
			},
		);
		inner.insert_lru(id);
		Some((id, result.width, result.height, result.rgba))
	}

	/// Backwards-compatible alias for static image storage.
	pub fn store(&self, result: ImageResult) -> Option<(u32, u16, u16, Vec<u8>)> {
		self.store_static(result)
	}

	/// Store a fetched animation; returns the frame to send to the mod if the id is still known.
	pub fn store_animation(
		&self,
		result: AnimationResult,
	) -> Option<(u32, u16, u16, Vec<u16>, Vec<u8>)> {
		let Ok(mut inner) = self.inner.lock() else {
			return None;
		};
		let id = inner.pick_id_for_url(&result.url, true)?;
		inner.requested.remove(&id);
		let frame_count = result.durations.len();
		let frame_bytes = usize::from(result.width)
			.checked_mul(usize::from(result.height))?
			.checked_mul(4)?;
		let frames_total = frame_count.checked_mul(frame_bytes)?;
		let payload_len = 12usize
			.checked_add(frame_count.checked_mul(2)?)?
			.checked_add(frames_total)?;
		if result.width == 0
			|| result.height == 0
			|| frame_count == 0
			|| frame_count > crate::protocol::MAX_ANIMATION_FRAMES
			|| result.frames_rgba.len() != frames_total
			|| payload_len > crate::protocol::MAX_FRAME
		{
			return None;
		}
		inner.remove_cached(id);
		inner.cache_bytes = inner
			.cache_bytes
			.saturating_add(result.frames_rgba.len());
		inner.animations.insert(
			id,
			AnimationFrame {
				width: result.width,
				height: result.height,
				durations: result.durations.clone(),
				frames_rgba: result.frames_rgba.clone(),
			},
		);
		inner.insert_lru(id);
		Some((
			id,
			result.width,
			result.height,
			result.durations,
			result.frames_rgba,
		))
	}

	/// Frame for `image_need`: cached static/animation if present, else re-request the fetch
	/// using the stored metadata (avatar or media mode).
	pub fn resend(&self, id: u32) -> Option<Resend> {
		let Ok(mut inner) = self.inner.lock() else {
			return None;
		};
		if let Some(frame) = inner.frames.get(&id).cloned() {
			inner.lru.retain(|entry| *entry != id);
			inner.lru.push_back(id);
			return Some(Resend::Static {
				id,
				width: frame.width,
				height: frame.height,
				rgba: frame.rgba,
			});
		}
		if let Some(frame) = inner.animations.get(&id).cloned() {
			inner.lru.retain(|entry| *entry != id);
			inner.lru.push_back(id);
			return Some(Resend::Animation {
				id,
				width: frame.width,
				height: frame.height,
				durations: frame.durations,
				frames_rgba: frame.frames_rgba,
			});
		}
		if let Some(entry) = inner.by_id.get(&id).map(|entry| Entry {
			url: entry.url.clone(),
			mode: entry.mode,
		}) {
			// An explicit request retries a fetch that previously failed or was evicted.
			inner.requested.insert(id);
			let _ = inner.jobs.send(Job {
				url: entry.url,
				mode: entry.mode,
			});
		}
		None
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	fn registry(cap: usize) -> (Registry, tokio::sync::mpsc::UnboundedReceiver<Job>) {
		let (tx, rx) = tokio::sync::mpsc::unbounded_channel();
		(Registry::with_cap(tx, cap), rx)
	}

	fn result(url: &str, size: u16, fill: u8) -> ImageResult {
		ImageResult {
			url: url.to_owned(),
			width: size,
			height: size,
			rgba: vec![fill; usize::from(size) * usize::from(size) * 4],
		}
	}

	fn animation(url: &str, size: u16, frames: usize, fill: u8) -> AnimationResult {
		let frame_len = usize::from(size) * usize::from(size) * 4;
		AnimationResult {
			url: url.to_owned(),
			width: size,
			height: size,
			durations: vec![100; frames],
			frames_rgba: (0..frames)
				.flat_map(|index| vec![fill.wrapping_add(index as u8); frame_len])
				.collect(),
		}
	}

	#[test]
	fn cdn_urls_are_built_only_for_valid_hashes() {
		assert_eq!(
			avatar_url(model::Id(42), "abc_DEF123").as_deref(),
			Some("https://cdn.discordapp.com/avatars/42/abc_DEF123.png?size=64")
		);
		assert_eq!(avatar_url(model::Id(42), ""), None);
		assert_eq!(avatar_url(model::Id(42), "../evil"), None);
		assert_eq!(
			guild_icon_url(model::Id(7), "deadbeef").as_deref(),
			Some("https://cdn.discordapp.com/icons/7/deadbeef.png?size=64")
		);
		assert_eq!(
			group_icon_url(model::Id(9), "cafe").as_deref(),
			Some("https://cdn.discordapp.com/channel-icons/9/cafe.png?size=64")
		);
	}

	#[test]
	fn resize_outputs_square_rgba() {
		let source = DynamicImage::new_rgb8(128, 64);
		let rgba = resize_rgba(&source, AVATAR_SIZE);
		assert_eq!(rgba.len(), 48 * 48 * 4);
	}

	#[test]
	fn ids_are_stable_and_fetches_are_requested_once() {
		let (registry, mut jobs) = registry(1024 * 1024);
		let url = "https://cdn.discordapp.com/avatars/1/abc.png?size=64".to_owned();
		let first = registry.id_for(Some(url.clone()));
		let second = registry.id_for(Some(url.clone()));
		assert_eq!(first, second);
		assert_ne!(first, 0);
		assert_eq!(registry.id_for(None), 0);
		let job = jobs.try_recv().unwrap();
		assert_eq!(job.url, url);
		assert_eq!(job.mode, JobMode::Avatar);
		assert!(jobs.try_recv().is_err());
		// A different URL gets a different id and its own fetch.
		let other = registry.id_for(Some(
			"https://cdn.discordapp.com/avatars/2/def.png?size=64".to_owned(),
		));
		assert_ne!(other, first);
		assert!(jobs.try_recv().is_ok());
	}

	#[test]
	fn media_url_allowlist_rejects_bad_hosts_and_keeps_signed_queries() {
		for host in [
			"cdn.discordapp.com",
			"media.discordapp.net",
			"images-ext-1.discordapp.net",
			"images-ext-2.discordapp.net",
			"media.tenor.com",
			"c.tenor.com",
			"media1.tenor.com",
			"static.klipy.com",
			"static1.klipy.com",
			"static2.klipy.com",
			"media.giphy.com",
			"media0.giphy.com",
			"media4.giphy.com",
			"i.giphy.com",
		] {
			let url = format!("https://{host}/attachments/1/2/cat.png?ex=abc&is=def&hm=ghi");
			assert!(valid_media_url(&url), "{url}");
		}
		assert!(valid_media_url(
			"https://cdn.discordapp.com/attachments/1/2/cat.png?ex=1&is=2&hm=3"
		));
		for url in [
			"http://cdn.discordapp.com/attachments/1/2/cat.png",
			"https://cdn.discordapp.com.evil.test/cat.png",
			"https://user@cdn.discordapp.com/cat.png",
			"https://cdn.discordapp.com@evil.test/cat.png",
			"https://cdn.discordapp.com:8443/cat.png",
			"https://cdn.discordapp.com\\cat.png",
			"https://cdn.discordapp.com/cat\n.png",
			"https://example.com/cat.png",
			"",
			"data:image/png;base64,AAAA",
		] {
			assert!(!valid_media_url(url), "{url}");
		}
		let long = format!("https://cdn.discordapp.com/{}", "a".repeat(2048));
		assert!(!valid_media_url(&long));
	}

	#[test]
	fn media_id_predicts_dims_dedupes_jobs_and_returns_cached_without_refetch() {
		let (registry, mut jobs) = registry(1024 * 1024);
		let url = "https://cdn.discordapp.com/attachments/1/2/photo.png?ex=1";
		let first = registry.media_id(url, 800, 600, false);
		assert_ne!(first.id, 0);
		assert_eq!((first.width, first.height, first.animated), (352, 264, false));
		let second = registry.media_id(url, 800, 600, false);
		assert_eq!(second, first);
		let job = jobs.try_recv().unwrap();
		assert_eq!(job.url, url);
		assert_eq!(job.mode, JobMode::Media { animated_hint: false });
		assert!(jobs.try_recv().is_err(), "media job must be deduped");

		// Animated hint max side 160; unknown original dimensions use fixtures.
		let gif_url = "https://media.tenor.com/abc/tenor.gif";
		let gif = registry.media_id(gif_url, 800, 600, true);
		assert_eq!((gif.width, gif.height, gif.animated), (160, 120, true));
		assert_eq!(
			jobs.try_recv().unwrap().mode,
			JobMode::Media { animated_hint: true }
		);
		let unknown_static = registry.media_id(
			"https://media.discordapp.net/attachments/1/2/unknown.png",
			0,
			0,
			false,
		);
		assert_eq!((unknown_static.width, unknown_static.height), (352, 264));
		let unknown_anim =
			registry.media_id("https://media.discordapp.net/attachments/1/2/unknown.gif", 0, 0, true);
		assert_eq!((unknown_anim.width, unknown_anim.height), (160, 120));
		// Small images are never upscaled; aspect ratio is preserved.
		let small = registry.media_id(
			"https://media.discordapp.net/attachments/1/2/small.png",
			100,
			50,
			false,
		);
		assert_eq!((small.width, small.height), (100, 50));
		let wide = registry.media_id(
			"https://media.discordapp.net/attachments/1/2/wide.png",
			2000,
			500,
			false,
		);
		assert_eq!((wide.width, wide.height), (352, 88));

		// Invalid URLs get id 0 and schedule no job.
		while jobs.try_recv().is_ok() {}
		let invalid = registry.media_id("https://evil.example/x.png", 100, 100, false);
		assert_eq!(invalid.id, 0);
		assert!(jobs.try_recv().is_err());

		// Once cached, the same URL returns its id without scheduling another fetch.
		assert!(registry.store_static(result(url, 4, 7)).is_some());
		while jobs.try_recv().is_ok() {}
		let cached = registry.media_id(url, 800, 600, false);
		assert_eq!(cached.id, first.id);
		assert!(jobs.try_recv().is_err());
	}

	#[test]
	fn static_media_decodes_png_and_resizes_without_upscaling() {
		use image::{ImageFormat, Rgba, RgbaImage};
		let mut source = RgbaImage::new(800, 600);
		for (x, y, pixel) in source.enumerate_pixels_mut() {
			*pixel = Rgba([(x % 256) as u8, (y % 256) as u8, 128, 255]);
		}
		let mut png = Vec::new();
		DynamicImage::ImageRgba8(source)
			.write_to(&mut std::io::Cursor::new(&mut png), ImageFormat::Png)
			.unwrap();
		let url = "https://cdn.discordapp.com/attachments/1/2/photo.png";
		let MediaResult::Static(result) = decode_media_bytes(url, &png, false).unwrap() else {
			panic!("expected static result");
		};
		assert_eq!((result.url.as_str(), result.width, result.height), (url, 352, 264));
		assert_eq!(result.rgba.len(), 352 * 264 * 4);
		// Hinted-animated static output uses the 160 max side.
		let MediaResult::Static(hinted) = decode_media_bytes(url, &png, true).unwrap() else {
			panic!("expected static result");
		};
		assert_eq!((hinted.width, hinted.height), (160, 120));
		assert_eq!(hinted.rgba.len(), 160 * 120 * 4);
		// Small images keep their dimensions.
		let small = RgbaImage::from_pixel(40, 30, Rgba([1, 2, 3, 255]));
		let mut small_png = Vec::new();
		DynamicImage::ImageRgba8(small)
			.write_to(&mut std::io::Cursor::new(&mut small_png), ImageFormat::Png)
			.unwrap();
		let MediaResult::Static(small_result) =
			decode_media_bytes(url, &small_png, false).unwrap()
		else {
			panic!("expected static result");
		};
		assert_eq!((small_result.width, small_result.height), (40, 30));
		assert_eq!(small_result.rgba.len(), 40 * 30 * 4);

		assert!(decode_media_bytes(url, b"not an image", false).is_err());
	}

	fn encode_gif(width: u32, height: u32, delays_ms: &[u32]) -> Vec<u8> {
		use image::{Delay, Frame, Rgba, RgbaImage, codecs::gif::GifEncoder};
		let palette = [
			Rgba([255, 0, 0, 255]),
			Rgba([0, 255, 0, 255]),
			Rgba([0, 0, 255, 255]),
			Rgba([255, 255, 0, 255]),
		];
		let frames: Vec<Frame> = delays_ms
			.iter()
			.enumerate()
			.map(|(index, &delay)| {
				let image = RgbaImage::from_pixel(width, height, palette[index % palette.len()]);
				Frame::from_parts(
					image,
					0,
					0,
					Delay::from_numer_denom_ms(delay, 1),
				)
			})
			.collect();
		let mut buffer = Vec::new();
		{
			let mut encoder = GifEncoder::new(&mut buffer);
			encoder
				.set_repeat(image::codecs::gif::Repeat::Infinite)
				.unwrap();
			encoder.encode_frames(frames).unwrap();
		}
		buffer
	}

	#[test]
	fn animated_gif_decodes_resizes_and_clamps_delays() {
		let gif = encode_gif(400, 200, &[0, 10, 3000]);
		let url = "https://cdn.discordapp.com/attachments/1/2/party.gif";
		let MediaResult::Animation(result) = decode_media_bytes(url, &gif, false).unwrap() else {
			panic!("expected animation result");
		};
		assert_eq!((result.url.as_str(), result.width, result.height), (url, 160, 80));
		assert_eq!(result.durations, vec![100, 20, 2000]);
		assert_eq!(result.frames_rgba.len(), 3 * 160 * 80 * 4);
		// Distinct source colors survive as distinct frames.
		let frame_len = 160 * 80 * 4;
		assert_ne!(&result.frames_rgba[..frame_len], &result.frames_rgba[frame_len..2 * frame_len]);

		// A single-frame GIF falls back to the static decode path.
		let single = encode_gif(40, 20, &[100]);
		let MediaResult::Static(static_result) =
			decode_media_bytes(url, &single, true).unwrap()
		else {
			panic!("expected static result for single-frame GIF");
		};
		assert_eq!((static_result.width, static_result.height), (40, 20));
	}


	#[test]
	fn animated_webp_decodes_to_animation_frames() {
		// 4x4, three frames (red/green/blue) at 80/120/200 ms, generated by Pillow.
		const WEBP: &[u8] = &[82, 73, 70, 70, 24, 1, 0, 0, 87, 69, 66, 80, 86, 80, 56, 88, 10, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 3, 0, 0, 65, 78, 73, 77, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 65, 78, 77, 70, 74, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 3, 0, 0, 80, 0, 0, 2, 86, 80, 56, 32, 50, 0, 0, 0, 48, 1, 0, 157, 1, 42, 4, 0, 4, 0, 1, 64, 38, 37, 160, 0, 3, 112, 0, 254, 242, 235, 127, 255, 249, 176, 63, 246, 243, 255, 4, 122, 1, 255, 255, 210, 224, 255, 254, 151, 7, 255, 244, 184, 63, 244, 164, 0, 0, 0, 65, 78, 77, 70, 76, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 3, 0, 0, 120, 0, 0, 0, 86, 80, 56, 32, 52, 0, 0, 0, 52, 1, 0, 157, 1, 42, 4, 0, 4, 0, 0, 0, 38, 37, 160, 0, 3, 112, 0, 254, 233, 34, 31, 255, 247, 159, 63, 255, 185, 243, 255, 251, 159, 63, 232, 207, 255, 255, 41, 251, 255, 242, 56, 255, 255, 35, 143, 254, 80, 32, 0, 0, 65, 78, 77, 70, 70, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 3, 0, 0, 200, 0, 0, 0, 86, 80, 56, 32, 46, 0, 0, 0, 52, 1, 0, 157, 1, 42, 4, 0, 4, 0, 0, 0, 38, 37, 160, 0, 3, 112, 0, 254, 251, 85, 227, 255, 255, 75, 131, 255, 250, 92, 31, 255, 210, 224, 255, 210, 224, 255, 250, 213, 229, 87, 172, 171, 160, 0];
		let url = "https://static.klipy.com/s/party.webp";
		let MediaResult::Animation(result) = decode_media_bytes(url, WEBP, true).unwrap() else {
			panic!("expected animation result for animated WebP");
		};
		assert_eq!((result.url.as_str(), result.width, result.height), (url, 4, 4));
		assert_eq!(result.durations, vec![80, 120, 200]);
		assert_eq!(result.frames_rgba.len(), 3 * 4 * 4 * 4);
		let frame_len = 4 * 4 * 4;
		// Frames are distinct colours (red, green, blue).
		assert_ne!(&result.frames_rgba[..frame_len], &result.frames_rgba[frame_len..2 * frame_len]);
		assert_ne!(
			&result.frames_rgba[frame_len..2 * frame_len],
			&result.frames_rgba[2 * frame_len..]
		);
		assert!(result.frames_rgba[0] > 200 && result.frames_rgba[1] < 50);
	}

	#[test]
	fn long_gif_is_sampled_to_24_frames_and_keeps_total_duration() {
		let frame_count = 30usize;
		let delays = vec![40u32; frame_count];
		let gif = encode_gif(32, 32, &delays);
		let url = "https://media.tenor.com/abc/long.gif";
		let MediaResult::Animation(result) = decode_media_bytes(url, &gif, true).unwrap() else {
			panic!("expected animation result");
		};
		assert_eq!(result.durations.len(), MEDIA_MAX_FRAMES);
		assert_eq!(result.frames_rgba.len(), MEDIA_MAX_FRAMES * 32 * 32 * 4);
		assert_eq!(result.durations.iter().map(|d| u32::from(*d)).sum::<u32>(), 30 * 40);
		assert!(result.durations.iter().all(|d| (20..=2000).contains(d)));
	}

	#[test]
	fn cache_serves_image_need_and_evicts_over_capacity() {
		let frame_bytes = 4 * 4 * 4;
		let (registry, _jobs) = registry(frame_bytes * 2);
		let a = "https://cdn.discordapp.com/avatars/1/a.png?size=64".to_owned();
		let b = "https://cdn.discordapp.com/avatars/2/b.png?size=64".to_owned();
		let c = "https://cdn.discordapp.com/avatars/3/c.png?size=64".to_owned();
		let id_a = registry.id_for(Some(a.clone()));
		let id_b = registry.id_for(Some(b.clone()));
		let id_c = registry.id_for(Some(c.clone()));
		assert!(registry.store(result(&a, 4, 1)).is_some());
		assert!(registry.store(result(&b, 4, 2)).is_some());
		assert!(registry.store(result(&c, 4, 3)).is_some());
		// Only two fit; the oldest (a) was evicted.
		assert!(registry.resend(id_a).is_none());
		let Resend::Static {
			id,
			width,
			height,
			rgba,
		} = registry.resend(id_b).unwrap()
		else {
			panic!("expected static frame");
		};
		assert_eq!((id, width, height), (id_b, 4, 4));
		assert_eq!(rgba[0], 2);
		assert!(registry.resend(id_c).is_some());
		// Unknown ids do nothing.
		assert!(registry.resend(999_999).is_none());
	}

	#[test]
	fn eviction_and_resend_work_for_static_and_animation_media() {
		// Cap 500: static (64 B) + animation (128 B) + extra (400 B) cannot all fit.
		let (registry, mut jobs) = registry(500);
		let static_url = "https://cdn.discordapp.com/attachments/1/2/photo.png";
		let anim_url = "https://cdn.discordapp.com/attachments/1/2/party.gif";
		let static_info = registry.media_id(static_url, 4, 4, false);
		let anim_info = registry.media_id(anim_url, 4, 4, true);
		assert_ne!(static_info.id, 0);
		assert_ne!(anim_info.id, 0);
		while jobs.try_recv().is_ok() {}
		assert!(registry.store_static(result(static_url, 4, 1)).is_some());
		let stored = registry.store_animation(animation(anim_url, 4, 2, 5)).unwrap();
		assert_eq!(stored.0, anim_info.id);
		assert_eq!(stored.3, vec![100, 100]);

		// Cached resends return the exact frame kind without scheduling fetches.
		let static_resend = registry.resend(static_info.id).unwrap();
		assert!(matches!(static_resend, Resend::Static { .. }));
		let anim_resend = registry.resend(anim_info.id).unwrap();
		match anim_resend {
			Resend::Animation {
				id,
				width,
				height,
				durations,
				frames_rgba,
			} => {
				assert_eq!((id, width, height), (anim_info.id, 4, 4));
				assert_eq!(durations, vec![100, 100]);
				assert_eq!(frames_rgba.len(), 2 * 4 * 4 * 4);
			}
			_ => panic!("expected animation frame"),
		}
		assert!(jobs.try_recv().is_err());

		// A 400 B extra frame evicts both old entries while itself staying cached.
		let extra_url = "https://cdn.discordapp.com/attachments/3/4/extra.png";
		let extra_info = registry.media_id(extra_url, 10, 10, false);
		while jobs.try_recv().is_ok() {}
		assert!(registry.store_static(result(extra_url, 10, 9)).is_some());
		// Evicted media can be re-requested by media_id with a fresh fetch.
		let again = registry.media_id(static_url, 4, 4, false);
		assert_eq!(again.id, static_info.id);
		assert_eq!(
			jobs.try_recv().unwrap(),
			Job {
				url: static_url.to_owned(),
				mode: JobMode::Media { animated_hint: false }
			}
		);
		// And resend requeues both static and animation using their stored fetch modes.
		assert!(registry.resend(anim_info.id).is_none());
		assert_eq!(
			jobs.try_recv().unwrap(),
			Job {
				url: anim_url.to_owned(),
				mode: JobMode::Media { animated_hint: true }
			}
		);
		assert!(registry.resend(static_info.id).is_none());
		assert_eq!(
			jobs.try_recv().unwrap(),
			Job {
				url: static_url.to_owned(),
				mode: JobMode::Media { animated_hint: false }
			}
		);
		assert!(registry.resend(anim_info.id).is_none());
		assert_eq!(
			jobs.try_recv().unwrap(),
			Job {
				url: anim_url.to_owned(),
				mode: JobMode::Media { animated_hint: true }
			}
		);
		// The extra frame stayed cached.
		assert!(matches!(registry.resend(extra_info.id), Some(Resend::Static { .. })));
	}

	#[test]
	fn custom_emoji_urls_are_static_or_gif_and_allowlisted() {
		let png = custom_emoji_url(model::Id(123456789), false).unwrap();
		assert_eq!(png, "https://cdn.discordapp.com/emojis/123456789.png?size=48");
		let gif = custom_emoji_url(model::Id(123456789), true).unwrap();
		assert_eq!(gif, "https://cdn.discordapp.com/emojis/123456789.gif?size=48");
		assert!(valid_media_url(&png) && valid_media_url(&gif));
		assert_eq!(custom_emoji_url(model::Id(0), false), None);
		assert_eq!(custom_emoji_url(model::Id(0), true), None);
	}

	#[test]
	fn lazy_emoji_ids_reserve_without_fetch_and_resend_queues_fetch() {
		let (store, mut jobs) = registry(1024 * 1024);
		let static_id = store.emoji_id_lazy(model::Id(77), false);
		let gif_id = store.emoji_id_lazy(model::Id(77), true);
		assert_ne!(static_id, 0);
		assert_ne!(gif_id, 0);
		assert_ne!(static_id, gif_id, "static png and animated gif are distinct URLs");
		// Same emoji/animated pair always maps to the same image id and never fetches eagerly.
		assert_eq!(store.emoji_id_lazy(model::Id(77), false), static_id);
		assert_eq!(store.emoji_id_lazy(model::Id(77), true), gif_id);
		assert_eq!(store.emoji_id_lazy(model::Id(0), false), 0);
		assert!(jobs.try_recv().is_err(), "lazy emoji ids must not spawn jobs");

		// A later image_need (`resend`) queues the 48px fetch for lazy ids.
		assert!(store.resend(static_id).is_none());
		let job = jobs.try_recv().unwrap();
		assert_eq!(job.url, "https://cdn.discordapp.com/emojis/77.png?size=48");
		assert_eq!(job.mode, JobMode::Avatar);
		assert!(jobs.try_recv().is_err());

		assert!(store.resend(gif_id).is_none());
		let job = jobs.try_recv().unwrap();
		assert_eq!(job.url, "https://cdn.discordapp.com/emojis/77.gif?size=48");
		assert_eq!(job.mode, JobMode::Avatar);

		// The fetched static frame (first GIF frame is decoded as static RGBA too) caches under
		// the lazy id and is re-sent without another fetch.
		let png_url = "https://cdn.discordapp.com/emojis/77.png?size=48";
		let stored = store.store_static(result(png_url, 48, 5)).unwrap();
		assert_eq!(stored.0, static_id);
		assert_eq!((stored.1, stored.2), (48, 48));
		assert_eq!(stored.3.len(), 48 * 48 * 4);
		match store.resend(static_id).unwrap() {
			Resend::Static {
				id,
				width,
				height,
				rgba,
			} => {
				assert_eq!((id, width, height), (static_id, 48, 48));
				assert_eq!(rgba.len(), 48 * 48 * 4);
				assert_eq!(rgba[0], 5);
			}
			_ => panic!("expected cached static emoji frame"),
		}
		assert!(jobs.try_recv().is_err(), "cached image_need must not refetch");

		// Lazy emoji ids share the bounded LRU with every other image.
		let (small_registry, _small_jobs) = registry(48 * 48 * 4);
		let first = small_registry.emoji_id_lazy(model::Id(1), false);
		let second = small_registry.emoji_id_lazy(model::Id(2), false);
		assert!(small_registry
			.store_static(result("https://cdn.discordapp.com/emojis/1.png?size=48", 48, 1))
			.is_some());
		assert!(small_registry
			.store_static(result("https://cdn.discordapp.com/emojis/2.png?size=48", 48, 2))
			.is_some());
		assert!(small_registry.resend(first).is_none(), "oldest emoji frame was evicted");
		assert!(matches!(small_registry.resend(second), Some(Resend::Static { .. })));
	}

	#[test]
	fn malformed_results_are_rejected() {
		let (registry, _jobs) = registry(1024);
		let url = "https://cdn.discordapp.com/attachments/1/2/bad.png";
		registry.media_id(url, 2, 2, false);
		assert!(registry.store_static(result(url, 2, 1)).is_some());
		let other = "https://cdn.discordapp.com/attachments/1/2/bad.gif";
		registry.media_id(other, 2, 2, true);
		let mut bad = animation(other, 2, 2, 1);
		bad.frames_rgba.pop();
		assert!(registry.store_animation(bad).is_none());
		let mut too_many = animation(other, 1, 33, 1);
		too_many.durations = vec![100; 33];
		assert!(registry.store_animation(too_many).is_none());
	}
}
