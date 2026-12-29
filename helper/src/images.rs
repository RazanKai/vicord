//! Avatar / server icon fetching, downscaling and bounded caching.
//!
//! The helper assigns a stable u32 id per CDN URL and sends a kind-4 RGBA frame whenever a
//! snapshot references an id that is not cached yet. Fetched images are kept in a bounded LRU
//! (64 MiB) and re-sent on `image_need`.
use image::{DynamicImage, imageops::FilterType};
use std::{
	collections::{HashMap, HashSet, VecDeque},
	sync::Arc,
};

pub const AVATAR_SIZE: u32 = 48;
pub const EMOJI_SIZE: u32 = 24;
pub const MAX_CACHE_BYTES: usize = 64 * 1024 * 1024;
const MAX_DOWNLOAD_BYTES: usize = 4 * 1024 * 1024;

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

fn valid_hash(hash: &str) -> bool {
	!hash.is_empty()
		&& hash.len() <= 128
		&& hash
			.bytes()
			.all(|b| b.is_ascii_alphanumeric() || b == b'_')
}

/// Downscale any decoded image to `size`×`size` RGBA8.
pub fn resize_rgba(image: &DynamicImage, size: u32) -> Vec<u8> {
	image
		.resize_exact(size, size, FilterType::Triangle)
		.to_rgba8()
		.into_raw()
}

pub struct ImageResult {
	pub url: String,
	pub width: u16,
	pub height: u16,
	pub rgba: Vec<u8>,
}

/// Download and downscale one CDN image. Avatars and icons are square and become 48×48.
pub async fn fetch_image(client: &wreq::Client, url: &str, size: u32) -> Result<ImageResult, String> {
	if !url.starts_with("https://cdn.discordapp.com/") {
		return Err("unsupported image host".into());
	}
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
		.is_some_and(|length| length > MAX_DOWNLOAD_BYTES as u64)
	{
		return Err("image too large".into());
	}
	let bytes = response
		.bytes()
		.await
		.map_err(|_| "image read failed".to_owned())?;
	if bytes.len() > MAX_DOWNLOAD_BYTES {
		return Err("image too large".into());
	}
	let decoded = image::load_from_memory(&bytes).map_err(|_| "image decode failed".to_owned())?;
	let rgba = resize_rgba(&decoded, size);
	Ok(ImageResult {
		url: url.to_owned(),
		width: size as u16,
		height: size as u16,
		rgba,
	})
}

/// Spawn the image fetch worker on the tokio runtime. Jobs are CDN URLs; completed images come
/// back through `results`.
pub fn spawn_worker(
	runtime: &tokio::runtime::Handle,
	mut jobs: tokio::sync::mpsc::UnboundedReceiver<String>,
	results: tokio::sync::mpsc::UnboundedSender<ImageResult>,
) {
	runtime.spawn(async move {
		let client = client_core::fingerprint::client_builder().build().ok();
		while let Some(url) = jobs.recv().await {
			let Some(client) = client.as_ref() else {
				continue;
			};
			if let Ok(image) = fetch_image(client, &url, AVATAR_SIZE).await {
				let _ = results.send(image);
			}
		}
	});
}

struct Inner {
	next_id: u32,
	urls: HashMap<String, u32>,
	by_id: HashMap<u32, String>,
	frames: HashMap<u32, (u16, u16, Vec<u8>)>,
	lru: VecDeque<u32>,
	cache_bytes: usize,
	requested: HashSet<u32>,
	jobs: tokio::sync::mpsc::UnboundedSender<String>,
	cap: usize,
}

/// Controller-side image id registry and LRU cache. Cloning shares the same store.
#[derive(Clone)]
pub struct Registry {
	inner: Arc<std::sync::Mutex<Inner>>,
}

impl Registry {
	pub fn new(jobs: tokio::sync::mpsc::UnboundedSender<String>) -> Self {
		Self::with_cap(jobs, MAX_CACHE_BYTES)
	}

	pub fn with_cap(jobs: tokio::sync::mpsc::UnboundedSender<String>, cap: usize) -> Self {
		Self {
			inner: Arc::new(std::sync::Mutex::new(Inner {
				next_id: 1,
				urls: HashMap::new(),
				by_id: HashMap::new(),
				frames: HashMap::new(),
				lru: VecDeque::new(),
				cache_bytes: 0,
				requested: HashSet::new(),
				jobs,
				cap,
			})),
		}
	}

	/// Stable image id for a URL (0 = no image). Requests a fetch the first time an id is used.
	pub fn id_for(&self, url: Option<String>) -> u32 {
		let Some(url) = url else {
			return 0;
		};
		let Ok(mut inner) = self.inner.lock() else {
			return 0;
		};
		let id = if let Some(id) = inner.urls.get(&url) {
			*id
		} else {
			let id = inner.next_id;
			inner.next_id = inner.next_id.wrapping_add(1).max(1);
			inner.urls.insert(url.clone(), id);
			inner.by_id.insert(id, url.clone());
			id
		};
		if !inner.frames.contains_key(&id) && inner.requested.insert(id) {
			let _ = inner.jobs.send(url);
		}
		id
	}

	/// Store a fetched image; returns the frame to send to the mod if the id is still known.
	pub fn store(&self, result: ImageResult) -> Option<(u32, u16, u16, Vec<u8>)> {
		let Ok(mut inner) = self.inner.lock() else {
			return None;
		};
		let id = *inner.urls.get(&result.url)?;
		inner.requested.remove(&id);
		if result.rgba.len() != usize::from(result.width) * usize::from(result.height) * 4 {
			return None;
		}
		if let Some(old) = inner.frames.remove(&id) {
			inner.cache_bytes = inner.cache_bytes.saturating_sub(old.2.len());
		}
		inner.lru.retain(|entry| *entry != id);
		inner.cache_bytes += result.rgba.len();
		inner.frames.insert(
			id,
			(result.width, result.height, result.rgba.clone()),
		);
		inner.lru.push_back(id);
		while inner.cache_bytes > inner.cap {
			let Some(oldest) = inner.lru.pop_front() else {
				break;
			};
			if let Some((_, _, bytes)) = inner.frames.remove(&oldest) {
				inner.cache_bytes = inner.cache_bytes.saturating_sub(bytes.len());
			}
		}
		Some((id, result.width, result.height, result.rgba))
	}

	/// Frame for `image_need`: cached frame if present, else re-request the fetch.
	pub fn resend(&self, id: u32) -> Option<(u32, u16, u16, Vec<u8>)> {
		let Ok(mut inner) = self.inner.lock() else {
			return None;
		};
		if let Some((width, height, bytes)) = inner.frames.get(&id).cloned() {
			inner.lru.retain(|entry| *entry != id);
			inner.lru.push_back(id);
			return Some((id, width, height, bytes));
		}
		if let Some(url) = inner.by_id.get(&id).cloned() {
			// An explicit request retries a fetch that previously failed or was evicted.
			inner.requested.insert(id);
			let _ = inner.jobs.send(url);
		}
		None
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	fn registry(cap: usize) -> (Registry, tokio::sync::mpsc::UnboundedReceiver<String>) {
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
		assert_eq!(jobs.try_recv().unwrap(), url);
		assert!(jobs.try_recv().is_err());
		// A different URL gets a different id and its own fetch.
		let other = registry.id_for(Some(
			"https://cdn.discordapp.com/avatars/2/def.png?size=64".to_owned(),
		));
		assert_ne!(other, first);
		assert!(jobs.try_recv().is_ok());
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
		let (id, w, h, rgba) = registry.resend(id_b).unwrap();
		assert_eq!((id, w, h), (id_b, 4, 4));
		assert_eq!(rgba[0], 2);
		assert!(registry.resend(id_c).is_some());
		// Unknown ids do nothing.
		assert!(registry.resend(999_999).is_none());
	}
}
