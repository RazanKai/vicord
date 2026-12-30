//! Projects Serein's `client_core::State` into the compact JSON view model of
//! `specs/vicord/protocol.md`. Pure functions over state, an image registry and small caches,
//! so the projection can be unit-tested with Serein's own offline fixtures.
use crate::images::{self, Registry};
use client_core::State;
use model::{Channel, Id, Message, User};
use serde_json::{Value, json};
use std::collections::{HashMap, HashSet};

pub const TOAST_MAX_CHARS: usize = 200;
pub const PREVIEW_MAX_CHARS: usize = 120;
pub const MAX_SNAPSHOT_MESSAGES: usize = 250;
pub const DISCORD_EPOCH_MS: i64 = 1_420_070_400_000;
pub const REPLY_PREVIEW_MAX_CHARS: usize = 80;
const MAX_MESSAGE_CUSTOM_EMOJIS: usize = 64;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Preview {
	pub text: String,
	/// Message author display name, used for group DM previews ("Sam: bringing snacks").
	pub author: String,
	pub time_ms: i64,
	pub message_id: u64,
}

/// Last-message previews per conversation (channel id → preview), updated from live messages,
/// history pages and the bounded REST prefetch for DM rows. Bounded to 512 conversations.
#[derive(Default)]
pub struct Previews {
	map: HashMap<Id, Preview>,
}

impl Previews {
	pub fn new() -> Self {
		Self::default()
	}

	pub fn len(&self) -> usize {
		self.map.len()
	}

	pub fn is_empty(&self) -> bool {
		self.map.is_empty()
	}

	fn store(&mut self, channel: Id, preview: Preview) {
		if self.map.len() >= 512 && !self.map.contains_key(&channel) {
			if let Some(oldest) = self
				.map
				.iter()
				.min_by_key(|(_, preview)| preview.message_id)
				.map(|(id, _)| *id)
			{
				self.map.remove(&oldest);
			}
		}
		self.map.insert(channel, preview);
	}

	/// Record a live or history message preview; an older message never replaces a newer one.
	pub fn observe_named(&mut self, state: &State, message: &Message, author: &str) {
		if message.id.0 == 0 {
			return;
		}
		if self
			.map
			.get(&message.channel)
			.is_some_and(|current| current.message_id >= message.id.0)
		{
			return;
		}
		self.store(
			message.channel,
			Preview {
				text: message_preview(state, message),
				author: author.chars().take(64).collect(),
				time_ms: snowflake_time_ms(message.id),
				message_id: message.id.0,
			},
		);
	}

	pub fn observe(&mut self, state: &State, message: &Message) {
		self.observe_named(state, message, "");
	}

	/// Merge a REST-prefetched preview. Returns true when it was stored (newer than any cached
	/// preview for that channel); older or equal prefetches are ignored.
	pub fn apply_prefetch(&mut self, channel: Id, preview: Preview) -> bool {
		if preview.message_id == 0 {
			return false;
		}
		if self
			.map
			.get(&channel)
			.is_some_and(|current| current.message_id >= preview.message_id)
		{
			return false;
		}
		self.store(channel, preview);
		true
	}

	pub fn get(&self, channel: Id) -> Option<&Preview> {
		self.map.get(&channel)
	}
}

/// Build a DM-row preview from one REST message object (`GET /channels/{id}/messages?limit=1`
/// element). Only display fields are read and bounded; malformed entries return `None`.
pub fn preview_from_rest(value: &Value) -> Option<Preview> {
	let message_id = value["id"].as_str()?.parse::<u64>().ok().filter(|id| *id != 0)?;
	let author = value["author"]["global_name"]
		.as_str()
		.filter(|name| !name.trim().is_empty())
		.or_else(|| value["author"]["username"].as_str())
		.map(str::trim)
		.unwrap_or("");
	let author: String = author.chars().take(64).collect();
	let content = value["content"].as_str().unwrap_or("");
	// REST messages carry their mentioned users inline; resolve `<@id>` tags without State.
	let mentions: Vec<(Id, String)> = value["mentions"]
		.as_array()
		.map(|items| {
			items
				.iter()
				.take(32)
				.filter_map(|user| {
					let id = user["id"].as_str()?.parse::<u64>().ok().filter(|id| *id != 0)?;
					let name = user["global_name"]
						.as_str()
						.filter(|name| !name.trim().is_empty())
						.or_else(|| user["username"].as_str())
						.map(str::trim)?;
					(!name.is_empty()).then(|| (Id(id), name.chars().take(64).collect()))
				})
				.collect()
		})
		.unwrap_or_default();
	let resolved = resolve_tags(
		content,
		&|id| {
			mentions
				.iter()
				.find(|(user, _)| *user == id)
				.map(|(_, name)| name.clone())
		},
		&|_| None,
		&|_| None,
	);
	let collapsed = strip_custom_emoji(&resolved)
		.split_whitespace()
		.collect::<Vec<_>>()
		.join(" ");
	let placeholder = rest_attachment_placeholder(&value["attachments"]);
	let combined = match (collapsed.is_empty(), placeholder.is_empty()) {
		(false, true) => collapsed,
		(false, false) => format!("{collapsed} {placeholder}"),
		(true, false) => placeholder,
		(true, true) => String::new(),
	};
	let text = truncate_chars(&combined, PREVIEW_MAX_CHARS);
	let time_ms = value["timestamp"]
		.as_str()
		.and_then(parse_rfc3339_ms)
		.unwrap_or_else(|| snowflake_time_ms(Id(message_id)));
	Some(Preview {
		text,
		author,
		time_ms,
		message_id,
	})
}

fn parse_rfc3339_ms(text: &str) -> Option<i64> {
	let parsed = time::OffsetDateTime::parse(text, &time::format_description::well_known::Rfc3339).ok()?;
	parsed.unix_timestamp().checked_mul(1000)
}

fn rest_attachment_placeholder(attachments: &Value) -> String {
	let Some(items) = attachments.as_array() else {
		return String::new();
	};
	items
		.iter()
		.take(10)
		.map(|attachment| {
			let content_type = attachment["content_type"].as_str().unwrap_or("");
			let filename = attachment["filename"].as_str().unwrap_or("");
			let lower = content_type.to_ascii_lowercase();
			if lower.starts_with("video/")
				|| ["mov", "mp4", "webm", "mkv", "avi", "m4v"].iter().any(|ext| {
					filename
						.trim_start_matches("SPOILER_")
						.rsplit_once('.')
						.is_some_and(|(_, found)| found.eq_ignore_ascii_case(ext))
				}) {
				"[video]"
			} else if lower.starts_with("image/")
				|| ["png", "jpg", "jpeg", "gif", "webp", "bmp", "avif"].iter().any(|ext| {
					filename
						.trim_start_matches("SPOILER_")
						.rsplit_once('.')
						.is_some_and(|(_, found)| found.eq_ignore_ascii_case(ext))
				}) {
				"[image]"
			} else {
				"[file]"
			}
		})
		.collect::<Vec<_>>()
		.join(" ")
}

/// Direct channels that should get a bounded REST preview prefetch: most recent activity
/// first, skipping the open conversation, channels with a cached preview and channels already
/// requested this session.
pub fn channels_needing_preview(
	state: &State,
	previews: &Previews,
	requested: &std::collections::HashSet<Id>,
	limit: usize,
) -> Vec<Id> {
	direct_channels(state)
		.into_iter()
		.filter(|channel| {
			state.selected != Some(channel.id)
				&& previews.get(channel.id).is_none()
				&& !requested.contains(&channel.id)
		})
		.take(limit)
		.map(|channel| channel.id)
		.collect()
}

/// Unix milliseconds encoded in a Discord snowflake.
pub fn snowflake_time_ms(id: Id) -> i64 {
	((id.0 >> 22) as i64) + DISCORD_EPOCH_MS
}

/// Local `HH:MM` for a Unix-millisecond timestamp (`""` when unknown).
pub fn format_time_ms(ms: i64) -> String {
	if ms <= 0 {
		return String::new();
	}
	let Ok(utc) = time::OffsetDateTime::from_unix_timestamp(ms / 1000) else {
		return String::new();
	};
	let offset = time::UtcOffset::current_local_offset().unwrap_or(time::UtcOffset::UTC);
	let local = utc.to_offset(offset);
	format!("{:02}:{:02}", local.hour(), local.minute())
}

/// Replace Discord custom emoji `<:name:id>` / `<a:name:id>` with `:name:`.
pub fn strip_custom_emoji(text: &str) -> String {
	let mut out = String::with_capacity(text.len());
	let mut rest = text;
	while let Some(start) = rest.find('<') {
		out.push_str(&rest[..start]);
		let after = &rest[start..];
		let parsed = if let Some(body) = after.strip_prefix("<a:") {
			Some(body)
		} else if let Some(body) = after.strip_prefix("<:") {
			Some(body)
		} else {
			None
		};
		let Some(body) = parsed else {
			out.push('<');
			rest = &after[1..];
			continue;
		};
		let Some(end) = body.find('>') else {
			out.push('<');
			rest = &after[1..];
			continue;
		};
		let inner = &body[..end];
		let mut parts = inner.splitn(2, ':');
		let name = parts.next().unwrap_or("");
		let id = parts.next().unwrap_or("");
		let valid = !name.is_empty()
			&& !id.is_empty()
			&& id.bytes().all(|b| b.is_ascii_digit())
			&& name.chars().all(|c| !c.is_control() && !c.is_whitespace());
		if valid {
			out.push(':');
			out.push_str(name);
			out.push(':');
			rest = &body[end + 1..];
		} else {
			out.push('<');
			rest = &after[1..];
		}
	}
	out.push_str(rest);
	out
}

/// One custom server emoji tag parsed from message text (`<:name:id>` / `<a:name:id>`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CustomEmojiTag {
	pub id: Id,
	pub name: String,
	pub animated: bool,
}

/// Extract unique custom server emoji tags from text in first-seen order. Invalid tags and
/// non-numeric/zero ids are ignored, matching [`strip_custom_emoji`].
pub fn parse_custom_emoji_tags(text: &str) -> Vec<CustomEmojiTag> {
	let mut tags = Vec::new();
	let mut rest = text;
	while let Some(start) = rest.find('<') {
		let after = &rest[start..];
		let parsed = if let Some(body) = after.strip_prefix("<a:") {
			Some((true, body))
		} else if let Some(body) = after.strip_prefix("<:") {
			Some((false, body))
		} else {
			None
		};
		let Some((animated, body)) = parsed else {
			rest = &after[1..];
			continue;
		};
		let Some(end) = body.find('>') else {
			rest = &after[1..];
			continue;
		};
		let inner = &body[..end];
		let mut parts = inner.splitn(2, ':');
		let name = parts.next().unwrap_or("");
		let id = parts.next().unwrap_or("");
		let valid = !name.is_empty()
			&& !id.is_empty()
			&& id.bytes().all(|b| b.is_ascii_digit())
			&& name.chars().all(|c| !c.is_control() && !c.is_whitespace());
		if valid {
			if let Ok(value) = id.parse::<u64>()
				&& value != 0
				&& !tags.iter().any(|tag: &CustomEmojiTag| tag.id == Id(value))
			{
				tags.push(CustomEmojiTag {
					id: Id(value),
					name: name.to_owned(),
					animated,
				});
			}
			rest = &body[end + 1..];
		} else {
			rest = &after[1..];
		}
	}
	tags
}

/// Parse a Discord snowflake mention body (digits only, bounded) into an id.
fn parse_mention_id(digits: &str) -> Option<Id> {
	if digits.is_empty() || digits.len() > 20 || !digits.bytes().all(|byte| byte.is_ascii_digit()) {
		return None;
	}
	digits.parse::<u64>().ok().filter(|id| *id != 0).map(Id)
}

/// Replace Discord mention tags in one pass. `user_name`, `role_name` and `channel_name` return
/// the display name for an id (None → readable fallback `@user` / `@role` / `#channel`). Custom
/// emoji (`<:name:id>`, `<a:name:id>`), `@everyone`/`@here` and ordinary text are left intact.
fn resolve_tags(
	text: &str,
	user_name: &dyn Fn(Id) -> Option<String>,
	role_name: &dyn Fn(Id) -> Option<String>,
	channel_name: &dyn Fn(Id) -> Option<String>,
) -> String {
	fn prefixed(prefix: char, name: Option<String>, fallback: &str) -> String {
		match name.map(|name| name.trim().to_owned()).filter(|name| !name.is_empty()) {
			Some(name) if name.starts_with(prefix) => name,
			Some(name) => format!("{prefix}{name}"),
			None => fallback.to_owned(),
		}
	}
	let mut out = String::with_capacity(text.len());
	let mut rest = text;
	while let Some(start) = rest.find('<') {
		out.push_str(&rest[..start]);
		let after = &rest[start..];
		let tag = after
			.find('>')
			.filter(|close| *close <= 32)
			.map(|close| (&after[1..close], close + 1))
			.and_then(|(inner, consumed)| {
				let token = if let Some(body) = inner.strip_prefix("@&") {
					let id = parse_mention_id(body)?;
					prefixed('@', role_name(id), "@role")
				} else if let Some(body) = inner.strip_prefix('@') {
					let digits = body.strip_prefix('!').unwrap_or(body);
					let id = parse_mention_id(digits)?;
					prefixed('@', user_name(id), "@user")
				} else if let Some(body) = inner.strip_prefix('#') {
					let id = parse_mention_id(body)?;
					prefixed('#', channel_name(id), "#channel")
				} else {
					return None;
				};
				Some((token, consumed))
			});
		if let Some((token, consumed)) = tag {
			out.push_str(&token);
			rest = &after[consumed..];
		} else {
			out.push('<');
			rest = &after[1..];
		}
	}
	out.push_str(rest);
	out
}

fn find_mention_user_name(
	state: &State,
	guild: Option<Id>,
	id: Id,
	mentioned: &[model::User],
) -> Option<String> {
	if let Some(user) = mentioned.iter().find(|user| user.id == id) {
		return Some(state.user_display_name(user).to_owned());
	}
	if let Some(user) = state.user.as_ref().filter(|user| user.id == id) {
		return Some(state.user_display_name(user).to_owned());
	}
	for channel in &state.channels {
		if let Some(user) = channel.recipients.iter().find(|user| user.id == id) {
			return Some(state.user_display_name(user).to_owned());
		}
	}
	if let Some(user) = state.friend(id) {
		return Some(state.user_display_name(user).to_owned());
	}
	if let Some(list) = &state.members
		&& guild.is_none_or(|guild| list.guild == Some(guild))
		&& let Some(member) = list.slots.iter().flatten().find_map(|slot| match slot {
			model::MemberSlot::Person(member) if member.user.id == id => Some(member),
			_ => None,
		})
	{
		if let Some(nick) = member.nick.as_deref().filter(|nick| !nick.is_empty()) {
			return Some(nick.to_owned());
		}
		return Some(state.user_display_name(&member.user).to_owned());
	}
	if let Some(member) = state
		.voice
		.roster
		.iter()
		.find(|entry| entry.participant.user == id)
		.and_then(|entry| entry.member.as_ref())
	{
		if let Some(nick) = member.nick.as_deref().filter(|nick| !nick.is_empty()) {
			return Some(nick.to_owned());
		}
		return Some(state.user_display_name(&member.user).to_owned());
	}
	None
}

/// Resolve Discord mention tags in `text`: `<@id>`/`<@!id>` → `@DisplayName`,
/// `<@&role_id>` → `@Role`, `<#channel_id>` → `#channel`. Unknown ids fall back to `@user`,
/// `@role` or `#channel`; `@everyone`, `@here` and custom emoji tags are left untouched.
pub fn resolve_mentions(
	state: &State,
	guild: Option<Id>,
	text: &str,
	mentioned: &[model::User],
) -> String {
	let user_name = |id: Id| find_mention_user_name(state, guild, id, mentioned);
	let role_name = |id: Id| {
		guild
			.and_then(|guild| state.guild_roles(guild))
			.and_then(|roles| roles.iter().find(|role| role.id == id))
			.map(|role| role.name.clone())
	};
	let channel_name = |id: Id| state.channel(id).map(|channel| channel.name.clone());
	resolve_tags(text, &user_name, &role_name, &channel_name)
}

/// In-chat message-text rendering: mention tags resolved to names while custom server emoji
/// `<:name:id>` / `<a:name:id>` tags are preserved for the UI to render as images.
pub fn render_chat_text(
	state: &State,
	guild: Option<Id>,
	text: &str,
	mentioned: &[model::User],
) -> String {
	resolve_mentions(state, guild, text, mentioned)
}

/// Preview/toast message-text rendering: mention tags resolved to names, custom emoji to
/// `:name:` because the game notification font cannot draw colour custom emoji images.
pub fn render_message_text(
	state: &State,
	guild: Option<Id>,
	text: &str,
	mentioned: &[model::User],
) -> String {
	strip_custom_emoji(&render_chat_text(state, guild, text, mentioned))
}

fn is_image_attachment(attachment: &model::Attachment) -> bool {
	let content_type = attachment
		.content_type
		.as_deref()
		.map(|kind| kind.split(';').next().unwrap_or(kind).trim().to_ascii_lowercase());
	if content_type
		.as_deref()
		.is_some_and(|kind| kind.starts_with("image/"))
	{
		return true;
	}
	["png", "jpg", "jpeg", "gif", "webp", "bmp", "avif"].iter().any(|ext| {
		attachment
			.filename
			.trim_start_matches("SPOILER_")
			.rsplit_once('.')
			.is_some_and(|(_, found)| found.eq_ignore_ascii_case(ext))
	})
}

/// Short placeholder for a message's attachments: `[image]`, `[video]`, `[file]`, joined by
/// spaces, or `""` when there are none.
pub fn attachment_placeholder(message: &Message) -> String {
	attachment_placeholder_excluding(message, &HashSet::new())
}

/// Attachment placeholders for the UI message view, skipping attachments shown inline as media.
fn attachment_placeholder_excluding(
	message: &Message,
	consumed: &HashSet<usize>,
) -> String {
	message
		.attachments
		.iter()
		.take(10)
		.enumerate()
		.filter(|(index, _)| !consumed.contains(index))
		.map(|(_, attachment)| {
			if attachment.is_video() {
				"[video]"
			} else if is_image_attachment(attachment) {
				"[image]"
			} else {
				"[file]"
			}
		})
		.collect::<Vec<_>>()
		.join(" ")
}

const GIF_EMBED_HOSTS: &[&str] = &[
	"tenor.com",
	"www.tenor.com",
	"media.tenor.com",
	"c.tenor.com",
	"media1.tenor.com",
	"klipy.com",
	"www.klipy.com",
	"static.klipy.com",
	"static1.klipy.com",
	"static2.klipy.com",
	"giphy.com",
	"www.giphy.com",
	"media.giphy.com",
	"media0.giphy.com",
	"media1.giphy.com",
	"media2.giphy.com",
	"media3.giphy.com",
	"media4.giphy.com",
	"i.giphy.com",
];

const GIF_MEDIA_HOSTS: &[&str] = &[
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

fn url_host_lower(url: &str) -> Option<String> {
	url::Url::parse(url)
		.ok()?
		.host_str()
		.map(str::to_ascii_lowercase)
}

fn url_path_lower(url: &str) -> String {
	url.split(['?', '#'])
		.next()
		.unwrap_or(url)
		.to_ascii_lowercase()
}

/// Heuristic for whether an embed/attachment URL is an animated GIF/WebP image.
/// Tenor/Clip provider artwork is often an animated `.webp` (e.g. Klipy `gif_src`), while
/// `thumbnail` on a gifv embed is the static poster frame.
fn url_looks_gif(url: &str) -> bool {
	let path = url_path_lower(url);
	if path.ends_with(".gif") {
		return true;
	}
	if path.ends_with(".webp") {
		return url_host_lower(url).is_some_and(|host| GIF_MEDIA_HOSTS.contains(&host.as_str()));
	}
	if [
		".png", ".jpg", ".jpeg", ".avif", ".bmp", ".mp4", ".webm", ".mov",
	]
	.iter()
	.any(|extension| path.ends_with(extension))
	{
		return false;
	}
	url_host_lower(url).is_some_and(|host| GIF_MEDIA_HOSTS.contains(&host.as_str()))
}

fn attachment_looks_gif(attachment: &model::Attachment, url: &str) -> bool {
	let gif_type = attachment.content_type.as_deref().is_some_and(|kind| {
		kind.split(';')
			.next()
			.unwrap_or(kind)
			.trim()
			.eq_ignore_ascii_case("image/gif")
	});
	let gif_name = attachment
		.filename
		.trim_start_matches("SPOILER_")
		.rsplit_once('.')
		.is_some_and(|(_, extension)| extension.eq_ignore_ascii_case("gif"));
	attachment.media.animated || gif_type || gif_name || url_looks_gif(url)
}

/// Inline chat media for a message (max 4, deduped by URL) and the indices of attachments
/// consumed as media (so the UI attachment placeholder skips them).
fn message_media(message: &Message, images: &Registry) -> (Vec<Value>, HashSet<usize>) {
	let mut media = Vec::new();
	let mut used_urls: HashSet<String> = HashSet::new();
	let mut consumed: HashSet<usize> = HashSet::new();
	for (index, attachment) in message.attachments.iter().take(10).enumerate() {
		if media.len() >= 4 {
			break;
		}
		if !is_image_attachment(attachment) {
			continue;
		}
		let Some(url) = attachment
			.media
			.url
			.as_deref()
			.filter(|url| !url.is_empty())
			.or_else(|| attachment.media.proxy_url.as_deref().filter(|url| !url.is_empty()))
		else {
			continue;
		};
		if used_urls.contains(url) {
			continue;
		}
		let animated_hint = attachment_looks_gif(attachment, url);
		let info = images.media_id(
			url,
			attachment.media.width,
			attachment.media.height,
			animated_hint,
		);
		if info.id == 0 {
			continue;
		}
		used_urls.insert(url.to_owned());
		consumed.insert(index);
		media.push(json!({
			"id": info.id,
			"kind": if animated_hint { "gif" } else { "photo" },
			"width": info.width,
			"height": info.height,
		}));
	}
	for embed in message.embeds.iter().take(5) {
		if media.len() >= 4 {
			break;
		}
		let gifv = embed.kind.eq_ignore_ascii_case("gifv");
		let gif_provider = embed
			.url
			.as_deref()
			.and_then(url_host_lower)
			.is_some_and(|host| GIF_EMBED_HOSTS.contains(&host.as_str()));
		// gifv embeds put the animated GIF/WebP in `image` and the static first-frame poster in
		// `thumbnail`; prefer an animated-looking candidate and never pick the poster first.
		let mut candidates: Vec<&model::EmbedMedia> = Vec::with_capacity(3);
		if gifv {
			candidates.extend(embed.image.iter());
			candidates.extend(embed.thumbnail.iter());
			candidates.extend(embed.video.iter());
		} else if gif_provider {
			candidates.extend(embed.image.iter());
			candidates.extend(embed.thumbnail.iter());
		} else {
			candidates.extend(embed.image.iter());
		}
		fn media_url(m: &model::EmbedMedia) -> Option<&str> {
			m.url
				.as_deref()
				.filter(|url| !url.is_empty())
				.or_else(|| m.proxy_url.as_deref().filter(|url| !url.is_empty()))
		}
		let chosen = candidates
			.iter()
			.copied()
			.find(|m| media_url(m).is_some_and(|url| url_looks_gif(url) && !used_urls.contains(url)))
			.or_else(|| {
				candidates
					.iter()
					.copied()
					.find(|m| media_url(m).is_some_and(|url| !used_urls.contains(url)))
			});
		let Some(candidate) = chosen else {
			continue;
		};
		let Some(url) = media_url(candidate) else {
			continue;
		};
		let animated_hint = gifv || url_looks_gif(url);
		let (default_w, default_h) = if animated_hint { (160, 120) } else { (352, 264) };
		let orig_w = if candidate.width == 0 {
			default_w
		} else {
			candidate.width
		};
		let orig_h = if candidate.height == 0 {
			default_h
		} else {
			candidate.height
		};
		let info = images.media_id(url, orig_w, orig_h, animated_hint);
		if info.id == 0 {
			continue;
		}
		used_urls.insert(url.to_owned());
		media.push(json!({
			"id": info.id,
			"kind": if animated_hint { "gif" } else { "photo" },
			"width": info.width,
			"height": info.height,
		}));
	}
	(media, consumed)
}

/// One-line preview text for a message (no markdown processing, whitespace collapsed).
pub fn message_preview(state: &State, message: &Message) -> String {
	let guild = state.channel(message.channel).and_then(|channel| channel.guild);
	let display = message.display_text();
	let text = render_message_text(state, guild, &display, &message.mentions);
	let collapsed = text.split_whitespace().collect::<Vec<_>>().join(" ");
	let placeholder = attachment_placeholder(message);
	let combined = match (collapsed.is_empty(), placeholder.is_empty()) {
		(false, true) => collapsed,
		(false, false) => format!("{collapsed} {placeholder}"),
		(true, false) => placeholder,
		(true, true) => String::new(),
	};
	truncate_chars(&combined, PREVIEW_MAX_CHARS)
}

/// Truncate to `max` characters, appending `…` when anything was cut.
pub fn truncate_chars(text: &str, max: usize) -> String {
	if text.chars().count() <= max {
		return text.to_owned();
	}
	let keep = max.saturating_sub(1);
	let mut out: String = text.chars().take(keep).collect();
	out.push('…');
	out
}

/// Trim an outgoing message to Discord's 2000-character limit (no ellipsis, code-point safe).
pub fn trim_message_text(text: &str, limit: usize) -> String {
	if text.chars().count() <= limit {
		text.to_owned()
	} else {
		text.chars().take(limit).collect()
	}
}

fn avatar_id(images: &Registry, user: &User) -> u32 {
	images.id_for(user.avatar.as_deref().and_then(|hash| images::avatar_url(user.id, hash)))
}

fn presence_label(state: &State, user: Id) -> String {
	if let Some(presence) = state.presence_for(user) {
		return match presence.status.as_deref() {
			Some("online") => "online",
			Some("idle") => "idle",
			Some("dnd") => "dnd",
			Some("offline") | Some("invisible") => "offline",
			_ => "",
		}
		.to_owned();
	}
	if state.absent_presence_offline(user) {
		"offline".to_owned()
	} else {
		String::new()
	}
}

/// Display name of a DM/group conversation.
pub fn conversation_name(state: &State, channel: &Channel) -> String {
	if channel.guild.is_none() && channel.kind == 1 {
		if let Some(user) = channel.recipients.first() {
			return state.user_display_name(user).to_owned();
		}
	}
	if !channel.name.is_empty() {
		return channel.name.clone();
	}
	if channel.kind == 3 {
		let names: Vec<&str> = channel
			.recipients
			.iter()
			.map(|user| state.user_display_name(user))
			.collect();
		if !names.is_empty() {
			return names.join(", ");
		}
	}
	"Direct Message".to_owned()
}

/// CDN URL for a DM/group icon: group icon if set, else the first recipient's avatar.
pub(crate) fn dm_icon_url(channel: &Channel) -> Option<String> {
	if channel.guild.is_some() {
		return None;
	}
	if channel.kind == 3 {
		if let Some(hash) = channel.icon.as_deref() {
			return images::group_icon_url(channel.id, hash);
		}
		return channel
			.recipients
			.first()
			.and_then(|user| user.avatar.as_deref().and_then(|hash| images::avatar_url(user.id, hash)));
	}
	channel
		.recipients
		.first()
		.and_then(|user| user.avatar.as_deref().and_then(|hash| images::avatar_url(user.id, hash)))
}

fn group_people(state: &State, channel: &Channel) -> usize {
	let own = state.user.as_ref().map(|user| user.id);
	channel
		.recipients
		.iter()
		.filter(|user| Some(user.id) != own)
		.count()
		+ 1
}

fn is_direct(channel: &Channel) -> bool {
	channel.guild.is_none() && matches!(channel.kind, 1 | 3)
}

/// Unread count and whether the channel has an unread mention.
pub fn unread_of(state: &State, channel: &Channel) -> (u32, bool) {
	let count = state.unread_count(channel.id);
	let mention = state.mention_count(channel.id) > 0;
	let unread = state.channel_unread(channel) == Some(true) || count > 0;
	let unread = if unread { count.max(1) } else { 0 };
	(unread, mention)
}

/// Total unread messages across direct and server conversations (drives the tile dot).
pub fn total_unread(state: &State) -> u32 {
	state
		.channels
		.iter()
		.filter(|channel| channel.supports_text() || channel.is_guild_voice())
		.map(|channel| unread_of(state, channel).0)
		.fold(0u32, u32::saturating_add)
}

fn latest_message_text(state: &State, channel: &Channel, previews: &Previews) -> (String, String) {
	let is_group = channel.kind == 3;
	if state.selected == Some(channel.id)
		&& let Some(message) = state.timeline.iter().next_back()
	{
		let text = message_preview(state, message);
		let text = if is_group && !text.is_empty() {
			truncate_chars(
				&format!("{}: {text}", state.message_author_name(message)),
				PREVIEW_MAX_CHARS,
			)
		} else {
			text
		};
		return (text, format_time_ms(snowflake_time_ms(message.id)));
	}
	match previews.get(channel.id) {
		Some(preview) => {
			let text = if is_group && !preview.author.is_empty() && !preview.text.is_empty() {
				truncate_chars(&format!("{}: {}", preview.author, preview.text), PREVIEW_MAX_CHARS)
			} else {
				preview.text.clone()
			};
			(text, format_time_ms(preview.time_ms))
		}
		None => (String::new(), String::new()),
	}
}

/// DM / group DM row for `dms_home` / `dms`.
pub fn dm_row_json(state: &State, channel: &Channel, images: &Registry, previews: &Previews) -> Value {
	let is_group = channel.kind == 3;
	let status = if is_group {
		String::new()
	} else {
		channel
			.recipients
			.first()
			.map(|user| presence_label(state, user.id))
			.unwrap_or_default()
	};
	let (preview, time) = latest_message_text(state, channel, previews);
	let (unread, mention) = unread_of(state, channel);
	let name = conversation_name(state, channel);
	let icon = images.id_for(dm_icon_url(channel));
	json!({
		"id": channel.id.to_string(),
		"name": name,
		"is_group": is_group,
		"icon": icon,
		"color": 0,
		"status": status,
		"preview": preview,
		"time": time,
		"unread": unread,
		"mention": mention,
	})
}

/// Direct channels (DMs and group DMs) sorted by recent activity, newest first.
pub fn direct_channels(state: &State) -> Vec<&Channel> {
	let mut rows: Vec<&Channel> = state
		.channels
		.iter()
		.filter(|channel| is_direct(channel) && state.can_view(channel.id))
		.collect();
	rows.sort_by_key(|channel| {
		let activity = state.channel_activity(channel);
		std::cmp::Reverse((activity, channel.id))
	});
	rows
}

pub fn dms_items(state: &State, images: &Registry, previews: &Previews) -> Vec<Value> {
	direct_channels(state)
		.into_iter()
		.take(100)
		.map(|channel| dm_row_json(state, channel, images, previews))
		.collect()
}

fn guild_unread(state: &State, guild: Id) -> (u32, bool) {
	let mut count = 0u32;
	let mut mention = false;
	for channel in state.channels.iter().filter(|c| c.guild == Some(guild)) {
		if !(channel.supports_text() || channel.is_guild_voice()) || !state.can_view(channel.id) {
			continue;
		}
		let (unread, has_mention) = unread_of(state, channel);
		count = count.saturating_add(unread);
		mention |= has_mention;
	}
	(count, mention)
}

/// Account block for the `status` event (present while online).
pub fn account_json(state: &State, images: &Registry) -> Option<Value> {
	let user = state.user.as_ref()?;
	let display = state.user_display_name(user).to_owned();
	Some(json!({
		"id": user.id.to_string(),
		"name": user.name,
		"display": display,
		"avatar": avatar_id(images, user),
		"status": "online",
		"color": 0,
	}))
}

/// `you` block shared by `dms_home`: account plus unread direct-message count for the bell.
pub fn you_json(state: &State, images: &Registry) -> Option<Value> {
	let user = state.user.as_ref()?;
	let unread = state
		.channels
		.iter()
		.filter(|c| is_direct(c) && state.can_view(c.id))
		.map(|channel| unread_of(state, channel).0)
		.fold(0u32, u32::saturating_add);
	let display = state.user_display_name(user).to_owned();
	Some(json!({
		"id": user.id.to_string(),
		"name": user.name,
		"display": display,
		"avatar": avatar_id(images, user),
		"status": "online",
		"unread": unread,
	}))
}

/// Guilds in Discord's saved server/folder display order: each folder's `guild_ids`
/// flattened in order (unknown guilds skipped), then any remaining joined guilds in READY
/// order. Falls back to READY order when no folder layout is known.
pub fn ordered_guilds(state: &State) -> Vec<&model::Guild> {
	let Some(folders) = &state.guild_folders else {
		return state.guilds.iter().collect();
	};
	let mut ordered = Vec::with_capacity(state.guilds.len());
	let mut seen = std::collections::BTreeSet::new();
	for folder in &folders.folders {
		for id in &folder.guild_ids {
			if !seen.insert(*id) {
				continue;
			}
			if let Some(guild) = state.guild(*id) {
				ordered.push(guild);
			}
		}
	}
	for guild in &state.guilds {
		if seen.insert(guild.id) {
			ordered.push(guild);
		}
	}
	ordered
}

/// Whether a server has anyone connected to one of its voice channels (roster entries or the
/// account's own active call in that guild).
pub fn guild_voice_active(state: &State, guild: Id) -> bool {
	state
		.voice
		.roster
		.iter()
		.any(|entry| entry.guild == guild)
		|| state
			.voice
			.active
			.as_ref()
			.is_some_and(|call| call.guild == Some(guild))
}

pub fn dms_home_json(state: &State, images: &Registry, previews: &Previews) -> Value {
	let you = you_json(state, images).unwrap_or_else(|| {
		json!({"id": "0", "name": "", "display": "", "avatar": 0, "status": "offline", "unread": 0})
	});
	let servers: Vec<Value> = ordered_guilds(state)
		.into_iter()
		.map(|guild| {
			let (unread, mention) = guild_unread(state, guild.id);
			let icon = images.id_for(
				guild
					.icon
					.as_deref()
					.and_then(|hash| images::guild_icon_url(guild.id, hash)),
			);
			json!({
				"id": guild.id.to_string(),
				"name": guild.name,
				"icon": icon,
				"color": 0,
				"unread": unread,
				"mention": mention,
				"voice_active": guild_voice_active(state, guild.id),
			})
		})
		.collect();
	json!({
		"t": "dms_home",
		"you": you,
		"servers": servers,
		"items": dms_items(state, images, previews),
	})
}

pub fn dms_json(state: &State, images: &Registry, previews: &Previews) -> Value {
	json!({"t": "dms", "items": dms_items(state, images, previews)})
}

pub fn friends_json(state: &State, images: &Registry) -> Value {
	let items: Vec<Value> = state
		.friends()
		.take(200)
		.map(|user| {
			let presence = state.presence_for(user.id);
			let status = presence_label(state, user.id);
			let activity = presence.and_then(|presence| {
				presence
					.activities
					.first()
					.map(|activity| activity.name.clone())
					.or_else(|| presence.custom_status.clone())
			});
			json!({
				"id": user.id.to_string(),
				"name": state.user_display_name(user),
				"avatar": avatar_id(images, user),
				"status": status,
				"activity": activity.unwrap_or_default(),
			})
		})
		.collect();
	json!({"t": "friends", "items": items})
}

fn channel_type(channel: &Channel) -> &'static str {
	if channel.kind == 4 {
		"category"
	} else if channel.is_guild_voice() {
		"voice"
	} else if matches!(channel.kind, 0 | 5) {
		"text"
	} else {
		"other"
	}
}

/// Connected members of a guild voice channel as `(display name, user)` pairs, in the same
/// order as the display list (own user first when connected via the active call).
fn voice_member_entries(state: &State, guild: Id, channel: Id) -> Vec<(String, Option<User>)> {
	let mut entries: Vec<(String, Option<User>)> = Vec::new();
	let own = state.user.as_ref().map(|user| user.id);
	let mut push = |name: String, user: Option<User>| {
		if !entries.iter().any(|(existing, _)| *existing == name) {
			entries.push((name, user));
		}
	};
	for entry in &state.voice.roster {
		if entry.guild != guild || entry.channel != channel {
			continue;
		}
		let member = entry.member.as_ref();
		let name = member
			.and_then(|member| member.nick.as_deref().filter(|nick| !nick.is_empty()))
			.map(str::to_owned)
			.or_else(|| {
				member.map(|member| state.user_display_name(&member.user).to_owned())
			})
			.unwrap_or_else(|| format!("User {}", entry.participant.user.0));
		// The account's own global user record carries its authoritative avatar.
		let user = if Some(entry.participant.user) == own {
			state.user.clone()
		} else {
			member.map(|member| member.user.clone())
		};
		push(name, user);
	}
	if let Some(call) = &state.voice.active
		&& call.guild == Some(guild)
		&& call.channel == channel
	{
		for participant in &call.participants {
			let roster_member = state
				.voice
				.roster
				.iter()
				.find(|entry| {
					entry.guild == guild && entry.participant.user == participant.user
				})
				.and_then(|entry| entry.member.as_ref());
			let (name, user) = if Some(participant.user) == own {
				let user = state.user.clone();
				let name = user
					.as_ref()
					.map(|user| state.user_display_name(user).to_owned())
					.unwrap_or_else(|| format!("User {}", participant.user.0));
				(name, user)
			} else if let Some(member) = roster_member {
				let name = member
					.nick
					.clone()
					.filter(|nick| !nick.is_empty())
					.unwrap_or_else(|| state.user_display_name(&member.user).to_owned());
				(name, Some(member.user.clone()))
			} else {
				let user = state
					.channel(channel)
					.and_then(|channel| {
						channel
							.recipients
							.iter()
							.find(|user| user.id == participant.user)
							.cloned()
					});
				let name = user
					.as_ref()
					.map(|user| state.user_display_name(user).to_owned())
					.unwrap_or_else(|| format!("User {}", participant.user.0));
				(name, user)
			};
			push(name, user);
		}
	}
	entries.truncate(64);
	entries
}

/// Names of members connected to a guild voice channel.
pub fn voice_members(state: &State, guild: Id, channel: Id) -> Vec<String> {
	voice_member_entries(state, guild, channel)
		.into_iter()
		.map(|(name, _)| name)
		.collect()
}

/// Connected members with their avatar image ids (0 when unknown), same order as
/// [`voice_members`].
pub fn voice_member_details(
	state: &State,
	guild: Id,
	channel: Id,
	images: &Registry,
) -> Vec<(String, u32)> {
	voice_member_entries(state, guild, channel)
		.into_iter()
		.map(|(name, user)| {
			let avatar = user
				.as_ref()
				.map(|user| avatar_id(images, user))
				.unwrap_or(0);
			(name, avatar)
		})
		.collect()
}

pub fn guild_json(state: &State, guild_id: Id, images: &Registry) -> Option<Value> {
	let guild = state.guild(guild_id)?;
	let icon = images.id_for(
		guild
			.icon
			.as_deref()
			.and_then(|hash| images::guild_icon_url(guild.id, hash)),
	);
	// Visible channels of this guild: categories, voice/stage channels and text-supporting
	// channels the account can view. Order is reconstructed below the way Discord mobile
	// displays it: uncategorised channels first, then each category followed by its own
	// children.
	let visible: Vec<&Channel> = state
		.channels
		.iter()
		.filter(|channel| channel.guild == Some(guild_id))
		.filter(|channel| {
			channel.kind == 4 || channel.is_guild_voice() || channel.supports_text()
		})
		.filter(|channel| channel.kind == 4 || state.can_view(channel.id))
		.collect();

	let mut categories: Vec<&Channel> = visible
		.iter()
		.copied()
		.filter(|channel| channel.kind == 4)
		.collect();
	categories.sort_by_key(|channel| (channel.position, channel.id));
	let category_ids: std::collections::BTreeSet<Id> =
		categories.iter().map(|category| category.id).collect();

	// A channel whose parent is missing or not a visible category of this guild is shown at
	// the top level, before every category.
	let mut uncategorised: Vec<&Channel> = visible
		.iter()
		.copied()
		.filter(|channel| channel.kind != 4)
		.filter(|channel| {
			channel
				.parent_id
				.is_none_or(|parent| !category_ids.contains(&parent))
		})
		.collect();
	uncategorised.sort_by_key(|channel| (channel.position, channel.id));

	let mut ordered: Vec<&Channel> = uncategorised;
	for category in categories {
		let mut children: Vec<&Channel> = visible
			.iter()
			.copied()
			.filter(|channel| channel.kind != 4 && channel.parent_id == Some(category.id))
			.collect();
		if children.is_empty() {
			// Discord hides categories that have no visible channels.
			continue;
		}
		children.sort_by_key(|channel| (channel.position, channel.id));
		ordered.push(category);
		ordered.extend(children);
	}

	let rows: Vec<Value> = ordered
		.into_iter()
		.take(500)
		.map(|channel| {
			let kind = channel_type(channel);
			let (unread, mention) = if kind == "category" {
				(0, false)
			} else {
				unread_of(state, channel)
			};
			let details = if kind == "voice" {
				voice_member_details(state, guild_id, channel.id, images)
			} else {
				Vec::new()
			};
			let members: Vec<&str> = details.iter().map(|(name, _)| name.as_str()).collect();
			let member_details: Vec<Value> = details
				.iter()
				.map(|(name, avatar)| json!({"name": name, "avatar": avatar}))
				.collect();
			json!({
				"id": channel.id.to_string(),
				"name": channel.name,
				"type": kind,
				"unread": unread,
				"mention": mention,
				"members": members,
				"member_details": member_details,
			})
		})
		.collect();
	Some(json!({
		"t": "guild",
		"id": guild.id.to_string(),
		"name": guild.name,
		"icon": icon,
		"color": 0,
		"channels": rows,
	}))
}

/// Message reactions projected from Serein's optimistic display, bounded to 64 entries.
fn reactions_json(state: &State, message: &Message, images: &Registry) -> Vec<Value> {
	let Some(reactions) = state.reactions.display(message) else {
		return Vec::new();
	};
	reactions
		.iter()
		.take(model::MAX_REACTIONS)
		.map(|reaction| {
			let (image, animated) = match reaction.emoji.id {
				Some(id) => {
					let animated = state
						.custom_emoji(id)
						.is_some_and(|(_, emoji)| emoji.animated);
					(images.emoji_id_lazy(id, animated), animated)
				}
				None => (0, false),
			};
			json!({
				"emoji": {
					"id": reaction.emoji.id.map(|id| id.to_string()),
					"name": reaction.emoji.name.as_deref(),
				},
				"count": reaction.count,
				"me": reaction.me,
				"me_burst": reaction.me_burst,
				"image": image,
				"animated": animated,
			})
		})
		.collect()
}

/// Unique custom emoji references from message text tags, bounded and lazily imaged.
fn custom_emojis_json(state: &State, text: &str, images: &Registry) -> Vec<Value> {
	let mut seen = HashSet::new();
	let mut out = Vec::new();
	for tag in parse_custom_emoji_tags(text) {
		if out.len() >= MAX_MESSAGE_CUSTOM_EMOJIS {
			break;
		}
		if !seen.insert(tag.id) {
			continue;
		}
		let catalog_animated = state
			.custom_emoji(tag.id)
			.is_some_and(|(_, emoji)| emoji.animated);
		let animated = tag.animated || catalog_animated;
		let image = images.emoji_id_lazy(tag.id, animated);
		out.push(json!({
			"id": tag.id.to_string(),
			"name": tag.name,
			"animated": animated,
			"image": image,
		}));
	}
	out
}

/// Best-effort forwarded origin: `#channel` when known, else server name, else "".
fn forwarded_from(state: &State, message: &Message) -> String {
	if !message.forwarded {
		return String::new();
	}
	let Some(origin) = message.forward_origin else {
		return String::new();
	};
	if let Some(channel) = state.channel(origin.channel)
		&& !channel.name.is_empty()
	{
		return format!("#{}", channel.name);
	}
	if let Some(guild) = origin.guild.and_then(|id| state.guild(id)) {
		return guild.name.clone();
	}
	String::new()
}

/// Bounded single-line snippet of the replied-to message when loaded and not deleted.
fn reply_text(state: &State, message: &Message) -> String {
	if message.reply_deleted {
		return String::new();
	}
	let Some(target) = message
		.reply_to
		.and_then(|id| state.timeline.get_display(id))
	else {
		return String::new();
	};
	let preview = message_preview(state, target);
	truncate_chars(&preview, REPLY_PREVIEW_MAX_CHARS)
}

/// Convert one message into the protocol message object.
pub fn message_json(
	state: &State,
	message: &Message,
	images: &Registry,
	known_names: &HashMap<Id, String>,
) -> Value {
	let own_id = state.user.as_ref().map(|user| user.id);
	let author = if message.is_system() {
		state
			
			.message_author_name(message)
			.to_owned()
	} else {
		let from_known = known_names.get(&message.author.id).cloned();
		from_known.unwrap_or_else(|| state.message_author_name(message).to_owned())
	};
	let guild = state.channel(message.channel).and_then(|channel| channel.guild);
	// Chat message text keeps custom emoji tags for in-chat image rendering; previews and
	// notification toasts still strip them to `:name:` via `render_message_text`.
	let text = if message.is_system() {
		let summary = message.display_text().into_owned();
		render_chat_text(state, guild, &summary, &message.mentions)
	} else {
		render_chat_text(state, guild, &message.content, &message.mentions)
	};
	let custom_emojis = custom_emojis_json(state, &text, images);
	let reactions = reactions_json(state, message, images);
	let reply_id = message.reply_to.map(|id| id.to_string());
	let reply_text = reply_text(state, message);
	let forwarded_from = forwarded_from(state, message);
	let mentions: Vec<String> = message
		.mentions
		.iter()
		.take(32)
		.map(|user| {
			known_names
				.get(&user.id)
				.cloned()
				.unwrap_or_else(|| state.user_display_name(user).to_owned())
		})
		.collect();
	let reply = message
		.reply_to
		.and_then(|id| {
			state.timeline.get_display(id).map(|original| {
				state
					
					.message_author_name(original)
					.to_owned()
			})
		})
		.unwrap_or_default();
	let (media, consumed_attachments) = message_media(message, images);
	let attachment = attachment_placeholder_excluding(message, &consumed_attachments);
	// Highest coloured role on the member, falling back to the message's roles and 0.
	let color = state.message_author_color(message).unwrap_or(0);
	json!({
		"id": message.id.to_string(),
		"author": author,
		"author_id": message.author.id.to_string(),
		"avatar": avatar_id(images, &message.author),
		"color": color,
		"time": format_time_ms(snowflake_time_ms(message.id)),
		"text": text,
		"own": own_id == Some(message.author.id),
		"system": message.is_system(),
		"mentions": mentions,
		"reply": reply,
		"reply_id": reply_id,
		"reply_text": reply_text,
		"reply_deleted": message.reply_deleted,
		"attachment": attachment,
		"media": media,
		"edited": message.edited,
		// Revision 18 additive fields; empty arrays are always present for deterministic shape.
		"reactions": reactions,
		"forwarded": message.forwarded,
		"forwarded_from": forwarded_from,
		"custom_emojis": custom_emojis,
	})
}

/// Names of users currently typing in the selected channel (bounded to 8).
pub fn typing_names(state: &State, now: std::time::Instant) -> Vec<String> {
	let Some(channel) = state.selected else {
		return Vec::new();
	};
	let Some(known) = state.channel(channel) else {
		return Vec::new();
	};
	state
		.typing_users(now)
		.take(8)
		.map(|user| {
			known
				.recipients
				.iter()
				.find(|recipient| recipient.id == user)
				.map(|recipient| state.user_display_name(recipient).to_owned())
				.unwrap_or_else(|| format!("User {}", user.0))
		})
		.collect()
}

/// Full snapshot for an open conversation/channel. `call` is the call object to embed when the
/// active or ringing call belongs to this channel.
pub fn channel_json(
	state: &State,
	channel_id: Id,
	images: &Registry,
	call: Option<Value>,
) -> Option<Value> {
	let channel = state.channel(channel_id)?;
	let guild = channel.guild.and_then(|guild| state.guild(guild));
	let kind = if is_direct(channel) {
		if channel.kind == 3 { "group" } else { "dm" }
	} else if channel.is_guild_voice() {
		"voice"
	} else {
		"text"
	};
	let title = conversation_name(state, channel);
	let subtitle = if channel.guild.is_none() {
		if channel.kind == 3 {
			format!("{} people", group_people(state, channel))
		} else {
			String::new()
		}
	} else {
		guild.map(|guild| guild.name.clone()).unwrap_or_default()
	};
	let icon = if is_direct(channel) {
		images.id_for(dm_icon_url(channel))
	} else {
		guild
			.and_then(|guild| {
				guild
					.icon
					.as_deref()
					.and_then(|hash| images::guild_icon_url(guild.id, hash))
			})
			.map(|url| images.id_for(Some(url)))
			.unwrap_or(0)
	};
	let voice_members = if channel.is_guild_voice() {
		channel
			.guild
			.map(|guild| voice_members(state, guild, channel_id))
			.unwrap_or_default()
	} else {
		Vec::new()
	};
	let selected = state.selected == Some(channel_id);
	let mut messages: Vec<Value> = Vec::new();
	if selected {
		let names = known_names_from_channel(state, channel);
		let mut all: Vec<&Message> = state.timeline.iter().collect();
		if all.len() > MAX_SNAPSHOT_MESSAGES {
			all.drain(..all.len() - MAX_SNAPSHOT_MESSAGES);
		}
		for message in all {
			messages.push(message_json(state, message, images, &names));
		}
	}
	let typing = if selected {
		typing_names(state, std::time::Instant::now())
	} else {
		Vec::new()
	};
	let has_more = selected
		&& state.timeline.row_count() > 0
		&& !state.older_exhausted
		&& state.freshness == model::Freshness::Fresh;
	let (unread, _) = unread_of(state, channel);
	// Server custom emoji catalog for the emoji picker Server tab. DMs/group DMs have none;
	// unknown catalogs (`None`) or unavailable entries are omitted. Image ids are lazy.
	let emojis: Vec<Value> = if is_direct(channel) {
		Vec::new()
	} else {
		channel
			.guild
			.zip(guild)
			.and_then(|(guild_id, guild)| {
				guild.emojis.as_ref().map(|emojis| {
					emojis
						.iter()
						.take(model::MAX_GUILD_EMOJIS)
						.filter(|emoji| {
							state
								.custom_emoji_unavailable_reason(channel_id, guild_id, emoji)
								.is_none()
						})
						.map(|emoji| {
							let image = images.emoji_id_lazy(emoji.id, emoji.animated);
							json!({
								"id": emoji.id.to_string(),
								"name": emoji.name.as_str(),
								"animated": emoji.animated,
								"image": image,
							})
						})
						.collect()
				})
			})
			.unwrap_or_default()
	};
	let mut value = json!({
		"t": "channel",
		"kind": kind,
		"id": channel.id.to_string(),
		"title": title,
		"subtitle": subtitle,
		"icon": icon,
		"color": 0,
		"voice_members": voice_members,
		"can_call": is_direct(channel),
		"messages": messages,
		"typing": typing,
		"has_more": has_more,
		"unread": unread,
		"emojis": emojis,
	});
	if let Some(call) = call {
		value["call"] = call;
	}
	Some(value)
}

fn known_names_from_channel(state: &State, channel: &Channel) -> HashMap<Id, String> {
	channel
		.recipients
		.iter()
		.map(|user| (user.id, state.user_display_name(user).to_owned()))
		.collect()
}

/// One `message` event payload.
pub fn message_event_json(
	state: &State,
	channel: Id,
	message: &Message,
	images: &Registry,
	known_names: &HashMap<Id, String>,
) -> Value {
	json!({
		"t": "message",
		"channel": channel.to_string(),
		"message": message_json(state, message, images, known_names),
	})
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct NotifySpec {
	pub kind: &'static str,
	pub title: String,
	pub text: String,
	pub duration_ms: u32,
	/// Conversation/channel the notification belongs to (used by the native Up-prompt).
	pub channel: Id,
	/// Sender/caller avatar image id (group icon or caller avatar for group calls), 0 if none.
	pub avatar: u32,
}

/// Decide whether a new incoming message raises a game toast, following the spec:
/// DMs and group DMs always (unless that conversation is open), server channels only when the
/// account is mentioned (and the channel is not open), never own or system messages.
pub fn notify_for_message(
	state: &State,
	message: &Message,
	open_conversation: Option<Id>,
	images: &Registry,
) -> Option<NotifySpec> {
	if message.is_system() || message.ephemeral {
		return None;
	}
	let own = state.user.as_ref()?.id;
	if message.author.id == own {
		return None;
	}
	let channel = state.channel(message.channel)?;
	if open_conversation == Some(message.channel) {
		return None;
	}
	if !(channel.supports_text()) || !state.can_view(channel.id) {
		return None;
	}
	let author = state.message_author_name(message).to_owned();
	let preview = message_preview(state, message);
	if channel.guild.is_none() && is_direct(channel) {
		// Full toast text in `title` ("Alex: are you on tonight?") as the mod expects; `text`
		// carries the trimmed preview for consumers that compose title/text themselves.
		let text = truncate_chars(&preview, TOAST_MAX_CHARS);
		let title = if preview.is_empty() {
			truncate_chars(&author, TOAST_MAX_CHARS)
		} else {
			truncate_chars(&format!("{author}: {preview}"), TOAST_MAX_CHARS)
		};
		return Some(NotifySpec {
			kind: "dm",
			title,
			text,
			duration_ms: 4500,
			channel: message.channel,
			avatar: avatar_id(images, &message.author),
		});
	}
	let mentioned = message.mentions.iter().any(|user| user.id == own) || message.mention_everyone;
	if channel.guild.is_some() && mentioned {
		let channel_name = format!("#{}", channel.name);
		let title = truncate_chars(
			&format!("{author} mentioned you in {channel_name}: {preview}"),
			TOAST_MAX_CHARS,
		);
		let body = if preview.is_empty() {
			format!("{author} mentioned you")
		} else {
			format!("{author} mentioned you: {preview}")
		};
		return Some(NotifySpec {
			kind: "mention",
			title,
			text: truncate_chars(&body, TOAST_MAX_CHARS),
			duration_ms: 4500,
			channel: message.channel,
			avatar: avatar_id(images, &message.author),
		});
	}
	None
}

/// Caller identity and names in a DM/group call, caller first.
fn call_names(state: &State, channel: &Channel) -> (String, Option<User>, Vec<String>) {
	let own = state.user.as_ref().map(|user| user.id);
	let recipient_names = |user: &User| state.user_display_name(user).to_owned();
	// Ringing users other than this account are the caller candidates.
	let ringing = state.voice.ringing(channel.id);
	let caller_user = channel
		.recipients
		.iter()
		.find(|user| Some(user.id) != own && ringing.contains(&user.id))
		.or_else(|| channel.recipients.iter().find(|user| Some(user.id) != own));
	let caller = caller_user
		.map(recipient_names)
		.unwrap_or_else(|| conversation_name(state, channel));
	let mut names = vec![caller.clone()];
	// Other recipients, then connected participants, caller first.
	for user in &channel.recipients {
		if Some(user.id) == own {
			continue;
		}
		let name = recipient_names(user);
		if !names.contains(&name) {
			names.push(name);
		}
	}
	for participant in state.voice.dm_participants(channel.id) {
		if Some(participant.user) == own {
			continue;
		}
		let name = state
			.voice
			.roster
			.iter()
			.find(|entry| entry.guild == Id(0) || entry.participant.user == participant.user)
			.and_then(|entry| entry.member.as_ref())
			.map(|member| state.user_display_name(&member.user).to_owned())
			.unwrap_or_else(|| format!("User {}", participant.user.0));
		if !names.contains(&name) {
			names.push(name);
		}
	}
	(caller, caller_user.cloned(), names)
}

/// Image id used to represent a DM/group call: group icon when the group has one, else the
/// caller/peer avatar; 0 when none or for guild calls.
pub(crate) fn call_avatar_id(state: &State, channel: &Channel, images: &Registry) -> u32 {
	if channel.guild.is_some() {
		return 0;
	}
	if channel.kind == 3
		&& let Some(hash) = channel.icon.as_deref()
		&& let Some(url) = images::group_icon_url(channel.id, hash)
	{
		return images.id_for(Some(url));
	}
	let (_, caller, _) = call_names(state, channel);
	caller
		.as_ref()
		.map(|user| avatar_id(images, user))
		.unwrap_or(0)
}

/// Toast for an incoming DM or group call. `None` for guild calls (never toasted).
pub fn incoming_call_notify(
	state: &State,
	channel_id: Id,
	images: &Registry,
) -> Option<NotifySpec> {
	let channel = state.channel(channel_id)?;
	if !is_direct(channel) {
		return None;
	}
	let (caller, _caller_user, names) = call_names(state, channel);
	let title = if channel.kind == 1 {
		format!("{caller} is calling you")
	} else {
		const SHOWN: usize = 3;
		let shown = if names.len() > SHOWN {
			format!("{} +{}", names[..SHOWN].join(", "), names.len() - SHOWN)
		} else {
			names.join(", ")
		};
		format!("{caller} started a group call · {shown}")
	};
	let title = truncate_chars(&title, TOAST_MAX_CHARS);
	Some(NotifySpec {
		kind: if channel.kind == 1 { "call_dm" } else { "call_group" },
		title,
		text: String::new(),
		duration_ms: 6000,
		channel: channel_id,
		avatar: call_avatar_id(state, channel, images),
	})
}

#[cfg(test)]
mod tests {
	use super::*;
	use model::Id;

	fn registry() -> Registry {
		let (tx, _rx) = tokio::sync::mpsc::unbounded_channel();
		Registry::new(tx)
	}

	#[test]
	fn snowflake_and_time_helpers_are_sane() {
		// Snowflake for 2023-01-01T00:00:00Z is (ms - epoch) << 22.
		let ms = 1_672_531_200_000i64;
		let id = Id(((ms - DISCORD_EPOCH_MS) as u64) << 22);
		assert_eq!(snowflake_time_ms(id), ms);
		assert_eq!(format_time_ms(0), "");
		assert!(format_time_ms(ms).contains(':'));
	}

	#[test]
	fn custom_emoji_tags_become_names_and_prose_is_untouched() {
		assert_eq!(strip_custom_emoji("hi <:wave:123456>!"), "hi :wave:!");
		assert_eq!(strip_custom_emoji("<a:party:99> yay"), ":party: yay");
		assert_eq!(strip_custom_emoji("a < b > c"), "a < b > c");
		assert_eq!(strip_custom_emoji("bad <:x:notdigits>"), "bad <:x:notdigits>");
	}

	#[test]
	fn message_text_is_trimmed_to_2000_chars_without_breaking_unicode() {
		let long = "é".repeat(2100);
		let trimmed = trim_message_text(&long, 2000);
		assert_eq!(trimmed.chars().count(), 2000);
		assert!(trimmed.chars().all(|c| c == 'é'));
		assert_eq!(trim_message_text("short", 2000), "short");
	}

	#[test]
	fn previews_are_truncated_with_an_ellipsis() {
		let text = "x".repeat(300);
		let short = truncate_chars(&text, 120);
		assert_eq!(short.chars().count(), 120);
		assert!(short.ends_with('…'));
		assert_eq!(truncate_chars("ok", 120), "ok");
	}

	#[test]
	fn attachment_placeholders_cover_image_video_file() {
		let mut message = test_support::message(10, Id(20));
		assert_eq!(attachment_placeholder(&message), "");
		message.attachments = vec![
			model::Attachment {
				id: Id(1),
				filename: "cat.PNG".into(),
				description: None,
				content_type: Some("image/png".into()),
				size: 10,
				media: model::EmbedMedia::default(),
				spoiler: false,
				duration_ms: None,
				waveform: Vec::new(),
			},
			model::Attachment {
				id: Id(2),
				filename: "clip.mp4".into(),
				description: None,
				content_type: Some("video/mp4".into()),
				size: 10,
				media: model::EmbedMedia::default(),
				spoiler: false,
				duration_ms: None,
				waveform: Vec::new(),
			},
			model::Attachment {
				id: Id(3),
				filename: "notes.txt".into(),
				description: None,
				content_type: Some("text/plain".into()),
				size: 10,
				media: model::EmbedMedia::default(),
				spoiler: false,
				duration_ms: None,
				waveform: Vec::new(),
			},
		];
		assert_eq!(attachment_placeholder(&message), "[image] [video] [file]");
	}

	#[test]
	fn fixture_state_projects_home_guild_channel_friends_and_messages() {
		let state = test_support::chat_demo_state();
		assert_eq!(state.selected, Some(Id(20)));
		let registry = registry();

		let channel = channel_json(&state, Id(20), &registry, None).unwrap();
		assert_eq!(channel["kind"], "text");
		assert_eq!(channel["title"], "getting-started");
		let messages = channel["messages"].as_array().unwrap();
		assert!(!messages.is_empty());
		for message in messages {
			for key in [
				"id", "author", "author_id", "avatar", "color", "time", "text", "own", "system",
				"mentions", "reply", "attachment", "media", "edited",
			] {
				assert!(message.get(key).is_some(), "message missing {key}: {message}");
			}
		}

		assert!(messages.iter().any(|m| !m["mentions"].as_array().unwrap().is_empty()));
		assert!(messages.iter().any(|m| !m["reply"].as_str().unwrap().is_empty()));
		// chat_demo_state's message with mention/channel tags is projected as readable names.
		assert!(messages.iter().any(|m| {
			m["text"].as_str().is_some_and(|text| {
				text.contains("@𝖘𝖓𝖎𝖎𝖝. (synthetic)") && text.contains("#long-form")
			})
		}));
		for message in messages {
			let text = message["text"].as_str().unwrap_or("");
			assert!(!text.contains("<@2>") && !text.contains("<#21>"), "raw tag left in {text}");
		}
		// chat_demo_state gives role 101 colour 0x68ada4 to several message authors.
		assert!(
			messages
				.iter()
				.any(|m| m["color"].as_u64() == Some(0x68ada4)),
			"role colour should be resolved from state roles"
		);

		let home = dms_home_json(&state, &registry, &Previews::new());
		assert_eq!(home["t"], "dms_home");
		assert_eq!(home["you"]["display"], "You (synthetic)");
		assert!(home["servers"]
			.as_array()
			.unwrap()
			.iter()
			.any(|server| server["name"] == "Synthetic workspace"));
		let group = home["items"]
			.as_array()
			.unwrap()
			.iter()
			.find(|row| row["is_group"] == true)
			.expect("fixture has a group DM");
		assert!(group["name"].as_str().unwrap().contains("Weekend plans"));

		let guild = guild_json(&state, Id(10), &registry).unwrap();
		let channels = guild["channels"].as_array().unwrap();
		assert!(channels.iter().any(|c| c["type"] == "category"));
		assert!(channels.iter().any(|c| c["type"] == "text"));
		assert!(channels.iter().all(|c| c.get("members").is_some()));

		let friends = friends_json(&test_support::friends_demo_state(), &registry);
		assert!(!friends["items"].as_array().unwrap().is_empty());
		for item in friends["items"].as_array().unwrap() {
			assert!(item["name"].as_str().is_some_and(|name| !name.is_empty()));
			assert!(item["avatar"].as_u64().is_some());
		}
	}

	#[test]
	fn fixture_call_object_matches_protocol_shape() {
		use crate::voice::{call_json, call_json_from, idle_call_json};
		let registry = registry();
		let mut state = test_support::call_demo_state();
		let call = call_json(&state, "AB12-CD34", false, &registry);
		assert_eq!(call["state"], "connected");
		assert_eq!(call["kind"], "dm");
		assert_eq!(call["title"], "Robin (synthetic)");
		assert_eq!(call["subtitle"], "Voice call");
		assert!(call["started_at"].as_u64().unwrap() > 0);
		assert_eq!(call["privacy_code"], "AB12-CD34");
		assert_eq!(call["muted"], false);
		let channel = call_json_from(&state, "", false, &registry, Some(1234));
		assert_eq!(channel["started_at"], 1234);
		// A ringing incoming call becomes ringing_in once no local call is active.
		state.voice.active = None;
		state.voice.incoming = Some(Id(22));
		let incoming = call_json(&state, "", false, &registry);
		assert_eq!(incoming["state"], "ringing_in");
		assert_eq!(incoming["kind"], "dm");
		assert_eq!(incoming["title"], "Robin (synthetic)");
		let notify = incoming_call_notify(&state, Id(22), &registry).unwrap();
		assert_eq!(notify.kind, "call_dm");
		assert!(notify.title.ends_with("is calling you"));
		assert_eq!(notify.text, "");
		assert_eq!(notify.channel, Id(22));
		assert_eq!(notify.avatar, 0, "fixture peer has no avatar hash");
		// With a peer avatar hash the call toast carries its image id.
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		state
			.channels
			.iter_mut()
			.find(|channel| channel.id == Id(22))
			.unwrap()
			.recipients[0]
			.avatar = Some("callerhash".into());
		let with_avatar = incoming_call_notify(&state, Id(22), &images).unwrap();
		assert_ne!(with_avatar.avatar, 0);
		assert_eq!(with_avatar.channel, Id(22));
		let mut requested = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			requested.push(job.url);
		}
		assert!(requested
			.iter()
			.any(|url| url.contains("callerhash.png?size=64")));
		let idle = idle_call_json(true);
		assert_eq!(idle["state"], "idle");
		assert_eq!(idle["kind"], "none");
		assert_eq!(idle["muted"], true);
	}

	#[test]
	fn notification_rules_cover_dm_mention_attachment_own_and_open_suppression() {
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let registry = Registry::new(jobs);
		let state = test_support::demo_state();
		let own = state.user.as_ref().unwrap().id;

		// Incoming guild message with a direct mention.
		let mut mention = test_support::message(501, Id(20));
		mention.content = "hey @you look at this".into();
		mention.mentions = vec![model::User {
			id: own,
			name: "You (synthetic)".into(),
			..mention.author.clone()
		}];
		let mut mention_with_avatar = mention.clone();
		mention_with_avatar.author.avatar = Some("mentionhash".into());
		let spec = notify_for_message(&state, &mention_with_avatar, None, &registry).unwrap();
		assert_eq!(spec.kind, "mention");
		assert_eq!(spec.channel, Id(20));
		assert_ne!(spec.avatar, 0, "mention notify carries the author avatar image id");
		assert!(spec.title.contains("mentioned you in #getting-started: hey @you look at this"));
		assert!(spec.title.chars().count() <= TOAST_MAX_CHARS);
		assert!(spec.text.contains("mentioned you: hey @you look at this"));
		// Suppressed when that channel is open.
		assert!(notify_for_message(&state, &mention, Some(Id(20)), &registry).is_none());

		// Ordinary server message: never notified.
		let ordinary = test_support::message(503, Id(20));
		assert!(notify_for_message(&state, &ordinary, None, &registry).is_none());

		// Own message (even id → author id 1): never notified.
		let own_message = test_support::message(502, Id(22));
		assert_eq!(own_message.author.id, own);
		assert!(notify_for_message(&state, &own_message, None, &registry).is_none());

		// Incoming DM with an attachment-only body shows the placeholder.
		let mut dm = test_support::message(505, Id(22));
		assert_ne!(dm.author.id, own);
		dm.content = String::new();
		dm.mentions.clear();
		dm.attachments = vec![model::Attachment {
			id: Id(1),
			filename: "photo.jpg".into(),
			description: None,
			content_type: Some("image/jpeg".into()),
			size: 10,
			media: model::EmbedMedia::default(),
			spoiler: false,
			duration_ms: None,
			waveform: Vec::new(),
		}];
		let mut dm_with_avatar = dm.clone();
		dm_with_avatar.author.avatar = Some("senderhash".into());
		let spec = notify_for_message(&state, &dm_with_avatar, None, &registry).unwrap();
		assert_eq!(spec.kind, "dm");
		assert_eq!(spec.title, "Robin (synthetic): [image]");
		assert_eq!(spec.text, "[image]");
		assert_eq!(spec.channel, Id(22));
		assert_ne!(spec.avatar, 0, "dm notify carries the sender avatar image id");
		let sender_url = format!(
			"https://cdn.discordapp.com/avatars/{}/senderhash.png?size=64",
			dm.author.id.0
		);
		let mut requested = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			requested.push(job.url);
		}
		assert!(requested.contains(&sender_url), "sender avatar must be registered: {requested:?}");
		assert!(notify_for_message(&state, &dm, Some(Id(22)), &registry).is_none());

		// Long previews are bounded well under the 200-char toast limit.
		let mut long = dm.clone();
		long.content = "word ".repeat(200);
		long.attachments.clear();
		long.mentions.clear();
		let spec = notify_for_message(&state, &long, None, &registry).unwrap();
		assert!(spec.text.chars().count() <= TOAST_MAX_CHARS);
		assert!(spec.title.chars().count() <= TOAST_MAX_CHARS);

		// Previews and unread total are bounded and monotonic.
		let mut previews = Previews::new();
		let mut first = test_support::message(601, Id(22));
		first.content = "hello".into();
		previews.observe(&state, &first);
		let mut older = test_support::message(599, Id(22));
		older.content = "stale".into();
		previews.observe(&state, &older);
		assert_eq!(previews.get(Id(22)).unwrap().text, "hello");
		assert!(total_unread(&state) > 0, "fixture READY carries unread read-state rows");
	}

	#[test]
	fn rest_preview_parsing_and_dm_row_merge_use_synthetic_cache() {
		use std::collections::HashSet;
		let rest = json!({
			"id": "123456789012345678",
			"content": "  hey   <:wave:42> **there**  ",
			"timestamp": "2026-12-29T12:34:56.000Z",
			"author": {"username": "robin_username", "global_name": "Robin"},
			"attachments": []
		});
		let parsed = preview_from_rest(&rest).unwrap();
		assert_eq!(parsed.author, "Robin");
		assert_eq!(parsed.text, "hey :wave: **there**");
		assert_eq!(parsed.message_id, 123_456_789_012_345_678);
		let expected_ms = time::OffsetDateTime::parse(
			"2026-12-29T12:34:56Z",
			&time::format_description::well_known::Rfc3339,
		)
		.unwrap()
		.unix_timestamp()
			* 1000;
		assert_eq!(parsed.time_ms, expected_ms);

		let attachment_only = json!({
			"id": "42",
			"content": "",
			"author": {"username": "sam"},
			"attachments": [{"filename": "clip.mp4", "content_type": "video/mp4"}]
		});
		let parsed_attachment = preview_from_rest(&attachment_only).unwrap();
		assert_eq!(parsed_attachment.text, "[video]");
		assert_eq!(parsed_attachment.author, "sam");
		assert!(preview_from_rest(&json!({"content": "missing id"})).is_none());

		let state = test_support::demo_state();
		let registry = registry();
		let mut previews = Previews::new();
		let dm = Id(22);
		let prefetched = Preview {
			text: "see you tonight".into(),
			author: "Robin".into(),
			time_ms: parsed.time_ms,
			message_id: 5000,
		};
		assert!(previews.apply_prefetch(dm, prefetched.clone()));
		// An older/equal prefetch never replaces a newer cached preview.
		assert!(!previews.apply_prefetch(
			dm,
			Preview {
				message_id: 4000,
				..prefetched.clone()
			}
		));
		let channel = state.channel(dm).unwrap();
		let row = dm_row_json(&state, channel, &registry, &previews);
		assert_eq!(row["preview"], "see you tonight");
		assert_eq!(row["time"], format_time_ms(parsed.time_ms));

		// A newer live message wins over the prefetched preview.
		let mut live = test_support::message(6000, dm);
		live.content = "live message".into();
		previews.observe_named(&state, &live, "Robin");
		assert_eq!(previews.get(dm).unwrap().text, "live message");
		assert_eq!(previews.get(dm).unwrap().author, "Robin");
		assert!(!previews.apply_prefetch(dm, prefetched));

		// Group DM rows prefix the author; 1:1 rows show the text alone.
		let group = direct_channels(&state)
			.into_iter()
			.find(|channel| channel.kind == 3)
			.expect("fixture has a group DM");
		let group_id = group.id;
		assert!(previews.apply_prefetch(
			group_id,
			Preview {
				text: "bringing snacks".into(),
				author: "Sam".into(),
				time_ms: parsed.time_ms,
				message_id: 7000,
			}
		));
		let group_row = dm_row_json(&state, group, &registry, &previews);
		assert_eq!(group_row["preview"], "Sam: bringing snacks");

		// Prefetch selection is bounded, skips cached channels and already requested ones.
		let mut requested = HashSet::new();
		let selected = channels_needing_preview(&state, &previews, &requested, 25);
		assert!(!selected.contains(&dm));
		assert!(!selected.contains(&group_id));
		let all = channels_needing_preview(&state, &Previews::new(), &requested, 25);
		assert!(all.len() <= 25);
		assert!(all.contains(&dm));
		let limited = channels_needing_preview(&state, &Previews::new(), &requested, 1);
		assert_eq!(limited.len(), 1);
		requested.insert(limited[0]);
		let after = channels_needing_preview(&state, &Previews::new(), &requested, 25);
		assert!(!after.contains(&limited[0]));
	}

	#[test]
	fn guild_channels_are_grouped_by_category_in_discord_order() {
		let mut state = test_support::chat_demo_state();
		let guild = Id(10);
		let template = state
			.channels
			.iter()
			.find(|channel| channel.id == Id(20))
			.unwrap()
			.clone();
		let mk = |id: u64, name: &str, kind: u8, parent: Option<u64>, position: i32| {
			let mut channel = template.clone();
			channel.id = Id(id);
			channel.name = name.to_owned();
			channel.kind = kind;
			channel.parent_id = parent.map(Id);
			channel.position = position;
			channel.guild = Some(guild);
			channel.recipients.clear();
			channel
		};
		// Categories at positions Information 0, Games 1, Text Channels 2, Voice Channels 3,
		// Empty Category 4. Child positions are interleaved across categories like the buggy
		// real-server layout that the old global sort jumbled.
		state.channels = vec![
			mk(100, "Information", 4, None, 0),
			mk(101, "Games", 4, None, 1),
			mk(102, "Text Channels", 4, None, 2),
			mk(103, "Voice Channels", 4, None, 3),
			mk(104, "Empty Category", 4, None, 4),
			// Information
			mk(200, "announcements", 0, Some(100), 1),
			mk(201, "rules", 0, Some(100), 5),
			// Games (voice channel has the lowest numeric position, as in the bug)
			mk(502, "party-games", 2, Some(101), 0),
			mk(501, "valorant", 0, Some(101), 1),
			mk(500, "minecraft", 0, Some(101), 2),
			// Text Channels
			mk(300, "general", 0, Some(102), 0),
			mk(302, "clips", 0, Some(102), 2),
			mk(301, "off-topic", 0, Some(102), 4),
			// Voice Channels (one stage channel at position 1)
			mk(400, "Lounge", 2, Some(103), 0),
			mk(701, "Stage", 13, Some(103), 1),
			mk(401, "Racing", 2, Some(103), 3),
			// Uncategorised: no parent, and a dangling parent that is not a visible category.
			mk(600, "welcome", 0, None, 2),
			mk(601, "status", 0, None, 0),
			mk(602, "orphan", 0, Some(9999), 0),
			// Not displayable / unsupported kinds are filtered out.
			mk(702, "forum-post-kind", 15, Some(102), 3),
			mk(703, "store", 6, None, 0),
		];
		state
			.permissions
			.replace(test_support::permission_snapshot(&state))
			.unwrap();
		state.invalidate_navigation();
		let registry = registry();
		let guild_json = guild_json(&state, guild, &registry).unwrap();
		let rows = guild_json["channels"].as_array().unwrap();
		let ids: Vec<&str> = rows.iter().map(|row| row["id"].as_str().unwrap()).collect();
		assert_eq!(
			ids,
			vec![
				"601", "602", "600", // uncategorised first, by (position, id)
				"100", "200", "201", // Information + its channels
				"101", "502", "501", "500", // Games + its channels (voice first by position)
				"102", "300", "302", "301", // Text Channels + its channels
				"103", "400", "701", "401", // Voice Channels + its channels (stage included)
			]
		);
		// Empty category 104 and unsupported kinds 702/703 are omitted.
		assert!(!ids.contains(&"104"));
		assert!(!ids.contains(&"702"));
		assert!(!ids.contains(&"703"));
		// Row shape and types are preserved.
		let by_id = |id: &str| rows.iter().find(|row| row["id"] == id).unwrap();
		assert_eq!(by_id("100")["type"], "category");
		assert_eq!(by_id("100")["name"], "Information");
		assert_eq!(by_id("103")["type"], "category");
		assert_eq!(by_id("502")["type"], "voice");
		assert_eq!(by_id("701")["type"], "voice");
		assert_eq!(by_id("400")["type"], "voice");
		assert_eq!(by_id("300")["type"], "text");
		assert_eq!(by_id("601")["type"], "text");
		for row in rows {
			let object = row.as_object().unwrap();
			assert_eq!(object.len(), 7, "unexpected fields: {row}");
			for key in [
				"id",
				"name",
				"type",
				"unread",
				"mention",
				"members",
				"member_details",
			] {
				assert!(object.contains_key(key), "missing {key}: {row}");
			}
			assert!(row["members"].is_array());
			assert!(row["member_details"].is_array());
		}
	}

	#[test]
	fn server_rail_follows_guild_folders_order_with_fallback() {
		use model::guild_folders::{Folder, Settings};
		let mut state = test_support::demo_state();
		let template = state.guilds[0].clone();
		for (id, name) in [(11u64, "Alpha"), (12, "Beta"), (13, "Gamma")] {
			let mut guild = template.clone();
			guild.id = Id(id);
			guild.name = name.into();
			guild.icon = None;
			state.guilds.push(guild);
		}
		state.invalidate_navigation();
		let registry = registry();
		let previews = Previews::new();
		let ids = |state: &State| -> Vec<String> {
			dms_home_json(state, &registry, &previews)["servers"]
				.as_array()
				.unwrap()
				.iter()
				.map(|server| server["id"].as_str().unwrap().to_owned())
				.collect()
		};

		// Fallback: READY guild order when no folder layout is known.
		state.guild_folders = None;
		assert_eq!(ids(&state), vec!["10", "11", "12", "13"]);
		let fallback: Vec<Id> = ordered_guilds(&state).iter().map(|guild| guild.id).collect();
		assert_eq!(fallback, vec![Id(10), Id(11), Id(12), Id(13)]);

		// Folder order: each folder's guild_ids in order, unknown skipped, duplicates once,
		// unfoldered single server folder in its place, remaining guilds appended in state order.
		state.guild_folders = Some(Settings {
			folders: vec![
				Folder {
					id: Some(1),
					guild_ids: vec![Id(12), Id(999), Id(11), Id(12)],
					name: None,
					color: None,
				},
				Folder {
					id: None,
					guild_ids: vec![Id(13)],
					name: None,
					color: None,
				},
			],
			version: 1,
		});
		assert_eq!(ids(&state), vec!["12", "11", "13", "10"]);

		// Every guild listed: pure folder order, nothing appended.
		state.guild_folders = Some(Settings {
			folders: vec![Folder {
				id: Some(1),
				guild_ids: vec![Id(13), Id(10), Id(11), Id(12)],
				name: Some("Friends".into()),
				color: Some(0x5865f2),
			}],
			version: 2,
		});
		assert_eq!(ids(&state), vec!["13", "10", "11", "12"]);
	}

	#[test]
	fn server_rail_voice_active_reflects_roster_and_active_guild_call() {
		let registry = registry();
		let previews = Previews::new();
		let voice_active = |state: &State| -> bool {
			dms_home_json(state, &registry, &previews)["servers"]
				.as_array()
				.unwrap()
				.iter()
				.find(|server| server["id"] == "10")
				.unwrap()["voice_active"]
				.as_bool()
				.unwrap()
		};

		// No roster entries and no active call: badge off.
		let mut state = test_support::demo_state();
		state.voice.roster.clear();
		state.voice.active = None;
		assert!(!guild_voice_active(&state, Id(10)));
		assert!(!voice_active(&state));

		// Roster entry in the guild alone turns the badge on.
		let mut voice_state = test_support::voice_demo_state();
		state.voice.roster = vec![voice_state.voice.roster[0].clone()];
		assert!(guild_voice_active(&state, Id(10)));
		assert!(voice_active(&state));
		assert!(!guild_voice_active(&state, Id(11)));

		// Active guild call alone turns the badge on as well.
		state.voice.roster.clear();
		state.voice.active = voice_state.voice.active.take();
		assert!(guild_voice_active(&state, Id(10)));
		assert!(voice_active(&state));
	}

	#[test]
	fn voice_channel_member_details_carry_names_and_avatar_ids() {
		let mut state = test_support::voice_demo_state();
		state.user.as_mut().unwrap().avatar = Some("ownhash".into());
		state.voice.roster[1]
			.member
			.as_mut()
			.unwrap()
			.user
			.avatar = Some("robinhash".into());
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let guild = guild_json(&state, Id(10), &images).unwrap();
		let rows = guild["channels"].as_array().unwrap();
		let voice = rows.iter().find(|row| row["id"] == "25").unwrap();
		assert_eq!(voice["type"], "voice");
		let names: Vec<&str> = voice["members"]
			.as_array()
			.unwrap()
			.iter()
			.map(|name| name.as_str().unwrap())
			.collect();
		assert_eq!(
			names,
			vec![
				"You (synthetic)",
				"Robin with a rather long display name",
				"Fern and the midnight orchestra"
			]
		);
		let details = voice["member_details"].as_array().unwrap();
		assert_eq!(details.len(), names.len());
		let detail_names: Vec<&str> = details
			.iter()
			.map(|detail| detail["name"].as_str().unwrap())
			.collect();
		assert_eq!(detail_names, names);
		let own_avatar = details[0]["avatar"].as_u64().unwrap();
		let robin_avatar = details[1]["avatar"].as_u64().unwrap();
		assert_ne!(own_avatar, 0, "own avatar comes from the account user");
		assert_ne!(robin_avatar, 0, "roster member avatar is resolved");
		assert_ne!(own_avatar, robin_avatar);
		assert_eq!(details[2]["avatar"], 0, "member without avatar hash gets 0");
		// The avatar URLs were registered with the image registry.
		let mut requested = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			requested.push(job.url);
		}
		assert!(requested
			.iter()
			.any(|url| url == "https://cdn.discordapp.com/avatars/1/ownhash.png?size=64"));
		assert!(requested
			.iter()
			.any(|url| url == "https://cdn.discordapp.com/avatars/2/robinhash.png?size=64"));
		// Non-voice rows carry an empty member_details array.
		let text = rows.iter().find(|row| row["type"] == "text").unwrap();
		assert_eq!(text["member_details"], json!([]));
	}


	#[test]
	fn mention_tags_resolve_to_names_in_message_text_and_previews() {
		let state = test_support::chat_demo_state();
		let registry = registry();
		let known = HashMap::new();
		let mut message = test_support::message(2001, Id(20));
		let mentioned_user = model::User {
			id: Id(2),
			name: "Robin".into(),
			..message.author.clone()
		};
		message.mentions = vec![mentioned_user];
		message.content = "hey <@2>, ping <@!2>! <@&101> see <#21> and <#999999>; <@&999999> <@999999999999999999> <:wave:1> <a:party:2> @everyone @here a < b > c".into();
		let row = message_json(&state, &message, &registry, &known);
		assert_eq!(
			row["text"],
			"hey @Robin, ping @Robin! @Synthetic colored role see #long-form and #channel; @role @user <:wave:1> <a:party:2> @everyone @here a < b > c"
		);
		let text = row["text"].as_str().unwrap();
		assert!(!text.contains("<@") && !text.contains("<#"));
		assert!(!text.contains("999999999999999999"));
		assert_eq!(row["mentions"], json!(["Robin"]));

		// Own user and DM recipients resolve even without a mentions array.
		assert_eq!(
			resolve_mentions(&state, Some(Id(10)), "hi <@1>", &[]),
			"hi @You (synthetic)"
		);
		assert_eq!(
			resolve_mentions(&state, Some(Id(10)), "hi <@2>", &[]),
			"hi @Robin (synthetic)"
		);
		// Unknown ids fall back to readable placeholders; literal text stays intact.
		assert_eq!(
			resolve_mentions(
				&state,
				Some(Id(10)),
				"<@123>, <@&456>, <#789>, @everyone, <@!321>!",
				&[]
			),
			"@user, @role, #channel, @everyone, @user!"
		);

		// Notification previews for DMs and mentions use resolved names too.
		let mut dm = test_support::message(2003, Id(22));
		dm.mentions = vec![
			state.user.clone().unwrap(),
			model::User {
				id: dm.author.id,
				name: "Robin".into(),
				..dm.author.clone()
			},
		];
		dm.content = "yo <@1> and <@!2>!".into();
		let notify = notify_for_message(&state, &dm, None, &registry).unwrap();
		assert_eq!(notify.kind, "dm");
		assert_eq!(notify.title, "Robin (synthetic): yo @You (synthetic) and @Robin!");
		assert_eq!(notify.text, "yo @You (synthetic) and @Robin!");
		assert!(!notify.title.contains("<@"));
		// DM row preview cache stores the resolved text as well.
		let mut previews = Previews::new();
		previews.observe_named(&state, &dm, "Robin (synthetic)");
		assert_eq!(
			previews.get(Id(22)).unwrap().text,
			"yo @You (synthetic) and @Robin!"
		);

		let mut mention = test_support::message(2005, Id(20));
		mention.mentions = vec![state.user.clone().unwrap()];
		mention.content = "<@1> check <#21> and <@!2>!".into();
		let notify = notify_for_message(&state, &mention, None, &registry).unwrap();
		assert_eq!(notify.kind, "mention");
		assert_eq!(
			notify.title,
			"Robin (synthetic) mentioned you in #getting-started: @You (synthetic) check #long-form and @Robin (synthetic)!"
		);
		assert_eq!(
			notify.text,
			"Robin (synthetic) mentioned you: @You (synthetic) check #long-form and @Robin (synthetic)!"
		);
		assert!(!notify.title.contains("<@") && !notify.title.contains("<#"));
	}

	fn attachment(
		id: u64,
		filename: &str,
		content_type: Option<&str>,
		url: Option<&str>,
		width: u32,
		height: u32,
	) -> model::Attachment {
		model::Attachment {
			id: Id(id),
			filename: filename.into(),
			description: None,
			content_type: content_type.map(str::to_owned),
			size: 100,
			media: model::EmbedMedia {
				url: url.map(str::to_owned),
				proxy_url: None,
				width,
				height,
				placeholder: Vec::new(),
				animated: false,
			},
			spoiler: false,
			duration_ms: None,
			waveform: Vec::new(),
		}
	}

	#[test]
	fn message_json_extracts_attachment_media_and_keeps_other_placeholders() {
		let state = test_support::demo_state();
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let mut message = test_support::message(3001, Id(22));
		message.content = String::new();
		message.mentions.clear();
		let photo = "https://cdn.discordapp.com/attachments/1/2/photo.png?ex=1";
		let gif = "https://cdn.discordapp.com/attachments/1/2/party.gif?ex=1";
		let photo2 = "https://cdn.discordapp.com/attachments/1/2/second.jpg";
		let photo3 = "https://cdn.discordapp.com/attachments/1/2/third.webp";
		let photo4 = "https://cdn.discordapp.com/attachments/1/2/fourth.png";
		message.attachments = vec![
			attachment(1, "photo.png", Some("image/png"), Some(photo), 800, 600),
			attachment(2, "clip.mp4", Some("video/mp4"), Some("https://cdn.discordapp.com/attachments/1/2/clip.mp4"), 0, 0),
			attachment(3, "party.gif", Some("image/gif"), Some(gif), 320, 240),
			attachment(4, "notes.txt", Some("text/plain"), Some("https://cdn.discordapp.com/attachments/1/2/notes.txt"), 0, 0),
			attachment(5, "second.jpg", Some("image/jpeg"), Some(photo2), 160, 100),
			attachment(6, "third.webp", Some("image/webp"), Some(photo3), 300, 300),
			attachment(7, "fourth.png", Some("image/png"), Some(photo4), 100, 100),
			attachment(8, "dupe.png", Some("image/png"), Some(photo), 800, 600),
			attachment(9, "evil.png", Some("image/png"), Some("https://evil.example/evil.png"), 100, 100),
		];
		message.embeds = vec![model::Embed {
			kind: "image".into(),
			image: Some(model::EmbedMedia {
				url: Some("https://cdn.discordapp.com/attachments/9/9/embed.png".into()),
				width: 400,
				height: 200,
				..model::EmbedMedia::default()
			}),
			..model::Embed::default()
		}];

		let row = message_json(&state, &message, &images, &HashMap::new());
		let media = row["media"].as_array().unwrap();
		assert_eq!(media.len(), 4, "media array is capped at four items");
		assert_eq!(media[0]["kind"], "photo");
		assert_eq!((media[0]["width"].as_u64(), media[0]["height"].as_u64()), (Some(352), Some(264)));
		assert_eq!(media[1]["kind"], "gif");
		assert_eq!((media[1]["width"].as_u64(), media[1]["height"].as_u64()), (Some(160), Some(120)));
		assert_eq!(media[2]["kind"], "photo");
		assert_eq!(media[2]["width"], 160);
		assert_eq!(media[3]["kind"], "photo");
		assert!(media.iter().all(|item| item["id"].as_u64().is_some_and(|id| id > 0)));
		// Video, file, the fifth image and the invalid-URL image stay placeholders; the
		// consumed photo/gif/duplicate/overflowed attachments are omitted from the placeholder.
		assert_eq!(row["attachment"], "[video] [file] [image] [image] [image]");
		// The legacy preview helper still renders image placeholders for notifications/REST.
		assert_eq!(message_preview(&state, &message), "[image] [video] [image] [file] [image] [image] [image] [image] [image]");

		let mut jobs = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			jobs.push(job);
		}
		assert!(jobs.iter().any(|job| job.url == photo
			&& job.mode == images::JobMode::Media { animated_hint: false }));
		assert!(jobs.iter().any(|job| job.url == gif
			&& job.mode == images::JobMode::Media { animated_hint: true }));
		assert!(!jobs.iter().any(|job| job.url.contains("fourth.png")), "beyond-cap media is not fetched");
		assert!(!jobs.iter().any(|job| job.url.contains("evil.example")));

		// A photo-only message has an empty attachment placeholder and one media entry.
		let mut photo_only = test_support::message(3002, Id(22));
		photo_only.content = String::new();
		photo_only.mentions.clear();
		photo_only.attachments = vec![attachment(
			10,
			"only.png",
			Some("image/png"),
			Some("https://cdn.discordapp.com/attachments/1/2/only.png"),
			200,
			100,
		)];
		let row = message_json(&state, &photo_only, &images, &HashMap::new());
		assert_eq!(row["attachment"], "");
		assert_eq!(row["media"].as_array().unwrap().len(), 1);
		assert_eq!(row["media"][0]["kind"], "photo");
	}

	#[test]
	fn embeds_become_gif_or_photo_media_and_dedup_with_attachments() {
		let state = test_support::demo_state();
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let mut message = test_support::message(3003, Id(22));
		message.content = String::new();
		message.mentions.clear();
		let thumb = "https://media.tenor.com/abc/tenor.gif";
		let image = "https://cdn.discordapp.com/attachments/5/5/embed.png?ex=2";
		message.attachments = vec![attachment(
			1,
			"dup.png",
			Some("image/png"),
			Some(image),
			300,
			150,
		)];
		let poster = "https://media.tenor.com/abc/tenor.png";
		let webp_gif = "https://static.klipy.com/s/party.webp";
		let webp_poster = "https://static.klipy.com/s/party.png";
		message.embeds = vec![
			model::Embed {
				kind: "gifv".into(),
				url: Some("https://tenor.com/view/abc".into()),
				image: Some(model::EmbedMedia {
					url: Some(thumb.into()),
					width: 498,
					height: 280,
					..model::EmbedMedia::default()
				}),
				thumbnail: Some(model::EmbedMedia {
					url: Some(poster.into()),
					width: 320,
					height: 180,
					..model::EmbedMedia::default()
				}),
				..model::Embed::default()
			},
			model::Embed {
				kind: "gifv".into(),
				url: Some("https://klipy.com/gifs/party".into()),
				image: Some(model::EmbedMedia {
					url: Some(webp_gif.into()),
					width: 480,
					height: 270,
					..model::EmbedMedia::default()
				}),
				thumbnail: Some(model::EmbedMedia {
					url: Some(webp_poster.into()),
					width: 320,
					height: 180,
					..model::EmbedMedia::default()
				}),
				..model::Embed::default()
			},
			model::Embed {
				kind: "image".into(),
				image: Some(model::EmbedMedia {
					url: Some(image.into()),
					width: 300,
					height: 150,
					..model::EmbedMedia::default()
				}),
				..model::Embed::default()
			},
			model::Embed {
				kind: "article".into(),
				author: Some(model::EmbedAuthor {
					name: "Author".into(),
					url: None,
					icon: Some(model::EmbedMedia {
						url: Some("https://cdn.discordapp.com/attachments/9/9/icon.png".into()),
						..model::EmbedMedia::default()
					}),
				}),
				..model::Embed::default()
			},
			model::Embed {
				kind: "article".into(),
				url: Some("https://tenor.com/view/provider".into()),
				thumbnail: Some(model::EmbedMedia {
					url: Some("https://media.tenor.com/xyz/preview.gif".into()),
					width: 200,
					height: 100,
					..model::EmbedMedia::default()
				}),
				..model::Embed::default()
			},
		];

		let row = message_json(&state, &message, &images, &HashMap::new());
		let media = row["media"].as_array().unwrap();
		assert_eq!(media.len(), 4, "attachment + three distinct embed media; icon ignored");
		assert_eq!(media[0]["kind"], "photo");
		assert_eq!((media[0]["width"].as_u64(), media[0]["height"].as_u64()), (Some(300), Some(150)));
		assert_eq!(media[1]["kind"], "gif");
		assert_eq!((media[1]["width"].as_u64(), media[1]["height"].as_u64()), (Some(160), Some(90)));
		assert_eq!(media[2]["kind"], "gif");
		assert_eq!((media[2]["width"].as_u64(), media[2]["height"].as_u64()), (Some(160), Some(90)));
		assert_eq!(media[3]["kind"], "gif");
		assert_eq!((media[3]["width"].as_u64(), media[3]["height"].as_u64()), (Some(160), Some(80)));
		// The consumed attachment is not repeated in the placeholder.
		assert_eq!(row["attachment"], "");

		let mut jobs = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			jobs.push(job);
		}
		// gifv picks the animated image, never the static thumbnail poster.
		assert!(jobs.iter().any(|job| job.url == thumb
			&& job.mode == images::JobMode::Media { animated_hint: true }));
		assert!(jobs.iter().any(|job| job.url == webp_gif
			&& job.mode == images::JobMode::Media { animated_hint: true }));
		assert!(!jobs.iter().any(|job| job.url == poster));
		assert!(!jobs.iter().any(|job| job.url == webp_poster));
		assert!(jobs.iter().any(|job| job.url == image));
		assert!(!jobs.iter().any(|job| job.url.contains("icon.png")));
		assert!(!jobs.iter().any(|job| job.url.contains("embed.png") && job.url != image));
	}

	#[test]
	fn reactions_json_projects_unicode_custom_me_and_optimistic_display() {
		use model::{Reaction, ReactionEmoji};
		let mut state = test_support::chat_demo_state();
		state.timeline.clear();
		let mut message = test_support::message(4001, Id(20));
		message.content = "react to me".into();
		message.reactions = Some(vec![
			Reaction {
				emoji: ReactionEmoji {
					id: None,
					name: Some("👍".into()),
				},
				count: 2,
				me: true,
				me_burst: false,
			},
			Reaction {
				emoji: ReactionEmoji {
					id: Some(Id(9002)),
					name: Some("serein_party".into()),
				},
				count: 1,
				me: false,
				me_burst: true,
			},
		]);
		state
			.timeline
			.insert(message.clone(), false, false)
			.unwrap();
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let row = message_json(&state, &message, &images, &HashMap::new());
		let reactions = row["reactions"].as_array().unwrap();
		assert_eq!(reactions.len(), 2);
		assert_eq!(reactions[0]["emoji"]["id"], serde_json::Value::Null);
		assert_eq!(reactions[0]["emoji"]["name"], "👍");
		assert_eq!(reactions[0]["count"], 2);
		assert_eq!(reactions[0]["me"], true);
		assert_eq!(reactions[0]["me_burst"], false);
		assert_eq!(reactions[0]["image"], 0);
		assert_eq!(reactions[0]["animated"], false);
		assert_eq!(reactions[1]["emoji"]["id"], "9002");
		assert_eq!(reactions[1]["emoji"]["name"], "serein_party");
		assert_eq!(reactions[1]["count"], 1);
		assert_eq!(reactions[1]["me"], false);
		assert_eq!(reactions[1]["me_burst"], true);
		assert!(reactions[1]["image"].as_u64().is_some_and(|id| id > 0));
		assert_eq!(reactions[1]["animated"], true);
		// Projection reserves lazy image ids only; nothing is fetched until image_need.
		assert!(job_rx.try_recv().is_err());

		// Optimistic display: prepare_reaction's preview wins over message.reactions.
		let command = state.prepare_reaction(
			message.id,
			ReactionEmoji {
				id: None,
				name: Some("🔥".into()),
			},
		);
		assert!(matches!(
			command,
			Some(client_core::Command::Reactions(
				client_core::reactions::Command::Set { add: true, .. }
			))
		));
		let optimistic = message_json(&state, &message, &images, &HashMap::new());
		let reactions = optimistic["reactions"].as_array().unwrap();
		assert_eq!(reactions.len(), 3);
		let fire = reactions
			.iter()
			.find(|reaction| reaction["emoji"]["name"] == "🔥")
			.unwrap();
		assert_eq!(fire["count"], 1);
		assert_eq!(fire["me"], true);
		assert_eq!(fire["emoji"]["id"], serde_json::Value::Null);
		assert_eq!(fire["image"], 0);
		// Existing counts/me flags remain as projected before the optimistic toggle.
		assert_eq!(reactions[0]["count"], 2);
		assert_eq!(reactions[0]["me"], true);
		assert_eq!(reactions[1]["count"], 1);
		assert!(job_rx.try_recv().is_err());

		// Removed/unknown custom reactions still project: catalog unknown -> animated false.
		let mut unknown = message.clone();
		unknown.id = Id(4002);
		unknown.reactions = Some(vec![Reaction {
			emoji: ReactionEmoji {
				id: Some(Id(123456)),
				name: None,
			},
			count: 1,
			me: false,
			me_burst: false,
		}]);
		state.reactions.reset();
		let row = message_json(&state, &unknown, &images, &HashMap::new());
		let reaction = &row["reactions"][0];
		assert_eq!(reaction["emoji"]["id"], "123456");
		assert_eq!(reaction["emoji"]["name"], serde_json::Value::Null);
		assert_eq!(reaction["animated"], false);
		assert!(reaction["image"].as_u64().is_some_and(|id| id > 0));
	}

	#[test]
	fn message_json_projects_reply_preview_deleted_and_forwarded_origin() {
		let mut state = test_support::chat_demo_state();
		state.timeline.clear();
		let mut target = test_support::message(4100, Id(20));
		target.content = format!(
			"first line\nsecond line <:serein_wave:9001> {}",
			"word ".repeat(30)
		);
		state
			.timeline
			.insert(target.clone(), false, false)
			.unwrap();
		let mut reply = test_support::message(4101, Id(20));
		reply.content = "my reply".into();
		reply.reply_to = Some(target.id);
		state
			.timeline
			.insert(reply.clone(), false, false)
			.unwrap();
		let registry = registry();
		let row = message_json(&state, &reply, &registry, &HashMap::new());
		assert_eq!(row["reply"], "You (synthetic)");
		assert_eq!(row["reply_id"], target.id.to_string());
		let snippet = row["reply_text"].as_str().unwrap();
		assert!(!snippet.is_empty());
		assert!(!snippet.contains('\n'), "reply snippet must be single-line: {snippet}");
		assert!(snippet.chars().count() <= REPLY_PREVIEW_MAX_CHARS);
		assert!(snippet.contains(":serein_wave:"));
		assert!(!snippet.contains("<:"));
		assert_eq!(row["reply_deleted"], false);

		// Deleted target: flag true and no snippet.
		let mut deleted = reply.clone();
		deleted.id = Id(4103);
		deleted.reply_deleted = true;
		let row = message_json(&state, &deleted, &registry, &HashMap::new());
		assert_eq!(row["reply_deleted"], true);
		assert_eq!(row["reply_text"], "");
		assert_eq!(row["reply_id"], target.id.to_string());

		// Unloaded target: empty snippet, author fallback empty.
		let mut unloaded = reply.clone();
		unloaded.id = Id(4104);
		unloaded.reply_to = Some(Id(999_999));
		let row = message_json(&state, &unloaded, &registry, &HashMap::new());
		assert_eq!(row["reply_id"], "999999");
		assert_eq!(row["reply_text"], "");
		assert_eq!(row["reply"], "");

		// Forwarded origin: known channel -> #name, else server name, else "".
		let mut forwarded = test_support::message(4105, Id(20));
		forwarded.forwarded = true;
		forwarded.forward_origin = Some(model::ForwardOrigin {
			guild: Some(Id(10)),
			channel: Id(20),
			message: Id(1),
		});
		let row = message_json(&state, &forwarded, &registry, &HashMap::new());
		assert_eq!(row["forwarded"], true);
		assert_eq!(row["forwarded_from"], "#getting-started");
		forwarded.forward_origin = Some(model::ForwardOrigin {
			guild: Some(Id(10)),
			channel: Id(999_999),
			message: Id(1),
		});
		let row = message_json(&state, &forwarded, &registry, &HashMap::new());
		assert_eq!(row["forwarded_from"], "Synthetic workspace");
		forwarded.forward_origin = Some(model::ForwardOrigin {
			guild: None,
			channel: Id(999_999),
			message: Id(1),
		});
		let row = message_json(&state, &forwarded, &registry, &HashMap::new());
		assert_eq!(row["forwarded_from"], "");
		forwarded.forwarded = false;
		forwarded.forward_origin = None;
		let row = message_json(&state, &forwarded, &registry, &HashMap::new());
		assert_eq!(row["forwarded"], false);
		assert_eq!(row["forwarded_from"], "");
	}

	#[test]
	fn custom_emoji_tags_are_preserved_in_chat_and_projected_as_lazy_metadata() {
		let state = test_support::chat_demo_state();
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let mut message = test_support::message(4201, Id(20));
		message.content = "hi <@1> <:serein_wave:9001> <a:serein_party:9002> <:serein_wave:9001> <a:unknown:42> <:bad:0> <:x:notdigits>".into();
		message.mentions.clear();
		let row = message_json(&state, &message, &images, &HashMap::new());
		assert_eq!(
			row["text"],
			"hi @You (synthetic) <:serein_wave:9001> <a:serein_party:9002> <:serein_wave:9001> <a:unknown:42> <:bad:0> <:x:notdigits>"
		);
		let custom = row["custom_emojis"].as_array().unwrap();
		assert_eq!(custom.len(), 3, "unique by id: {custom:?}");
		assert_eq!(custom[0]["id"], "9001");
		assert_eq!(custom[0]["name"], "serein_wave");
		assert_eq!(custom[0]["animated"], false);
		assert!(custom[0]["image"].as_u64().is_some_and(|id| id > 0));
		assert_eq!(custom[1]["id"], "9002");
		assert_eq!(custom[1]["name"], "serein_party");
		assert_eq!(custom[1]["animated"], true);
		assert!(custom[1]["image"].as_u64().is_some_and(|id| id > 0));
		assert_eq!(custom[2]["id"], "42");
		assert_eq!(custom[2]["name"], "unknown");
		assert_eq!(custom[2]["animated"], true);
		assert!(custom[2]["image"].as_u64().is_some_and(|id| id > 0));
		assert_ne!(custom[0]["image"], custom[1]["image"]);
		assert!(job_rx.try_recv().is_err(), "custom emoji images are fetched lazily");
		// Previews/toasts still strip tags to readable :name: text.
		let preview = message_preview(&state, &message);
		assert!(preview.contains(":serein_wave:") && preview.contains(":serein_party:"));
		assert!(preview.contains(":unknown:"));
		assert!(!preview.contains("<:serein_wave:"));
		assert!(!preview.contains("<a:serein_party:"));
		assert!(!preview.contains("<a:unknown:"));
		// Malformed non-digit tags are left as literal text; strip converts `<:bad:0>` to `:bad:`
		// while metadata parsing still ignores the zero id.
		assert!(preview.contains(":bad:") && preview.contains("<:x:notdigits>"));
		// System/regular custom emoji tag parsing ignores malformed and zero ids.
		let tags = parse_custom_emoji_tags("<:a:1> <a:b:2> <:a:1> <:bad:0> <:x:notdigits> a < b > c");
		assert_eq!(
			tags,
			vec![
				CustomEmojiTag {
					id: Id(1),
					name: "a".into(),
					animated: false
				},
				CustomEmojiTag {
					id: Id(2),
					name: "b".into(),
					animated: true
				},
			]
		);
	}

	#[test]
	fn channel_json_includes_usable_guild_emojis_lazily_and_omits_dm_emojis() {
		let mut state = test_support::chat_demo_state();
		let (jobs, mut job_rx) = tokio::sync::mpsc::unbounded_channel();
		let images = Registry::new(jobs);
		let channel = channel_json(&state, Id(20), &images, None).unwrap();
		let emojis = channel["emojis"].as_array().unwrap();
		assert_eq!(emojis.len(), 2);
		let wave = emojis.iter().find(|e| e["name"] == "serein_wave").unwrap();
		assert_eq!(wave["id"], "9001");
		assert_eq!(wave["animated"], false);
		assert!(wave["image"].as_u64().is_some_and(|id| id > 0));
		let party = emojis.iter().find(|e| e["name"] == "serein_party").unwrap();
		assert_eq!(party["id"], "9002");
		assert_eq!(party["animated"], true);
		assert!(party["image"].as_u64().is_some_and(|id| id > 0));
		assert_ne!(wave["image"], party["image"]);
		let mut emoji_jobs = Vec::new();
		while let Ok(job) = job_rx.try_recv() {
			emoji_jobs.push(job.url);
		}
		assert!(
			!emoji_jobs.iter().any(|url| url.contains("/emojis/")),
			"channel emojis are lazy image ids only: {emoji_jobs:?}"
		);

		// Voice channels expose the same server emoji catalog; DMs/group DMs do not.
		let voice = channel_json(&state, Id(25), &images, None).unwrap();
		assert_eq!(voice["emojis"].as_array().unwrap().len(), 2);
		let dm = channel_json(&state, Id(22), &images, None).unwrap();
		assert_eq!(dm["emojis"], serde_json::json!([]));
		let group = channel_json(&state, Id(29), &images, None).unwrap();
		assert_eq!(group["emojis"], serde_json::json!([]));

		// Unusable entries are filtered out via custom_emoji_unavailable_reason.
		state.guilds[0].emojis.as_mut().unwrap().extend([
			model::CustomEmoji {
				id: Id(9101),
				name: "unavailable".into(),
				animated: false,
				available: false,
				managed: false,
				roles: Some(vec![]),
			},
			model::CustomEmoji {
				id: Id(9102),
				name: "managed_bot".into(),
				animated: false,
				available: true,
				managed: true,
				roles: Some(vec![]),
			},
			model::CustomEmoji {
				id: Id(9103),
				name: "unknown_roles".into(),
				animated: false,
				available: true,
				managed: false,
				roles: None,
			},
		]);
		let channel = channel_json(&state, Id(20), &images, None).unwrap();
		let emojis = channel["emojis"].as_array().unwrap();
		assert_eq!(emojis.len(), 2, "unavailable entries filtered: {emojis:?}");

		// Unknown catalog (None) -> empty emojis list.
		state.guilds[0].emojis = None;
		let channel = channel_json(&state, Id(20), &images, None).unwrap();
		assert_eq!(channel["emojis"], serde_json::json!([]));
		while let Ok(job) = job_rx.try_recv() {
			assert!(!job.url.contains("/emojis/"), "no emoji fetch: {}", job.url);
		}
	}

	#[test]
	fn rest_preview_resolves_mention_tags_using_rest_mentions() {
		let value = json!({
			"id": "900",
			"content": "hi <@42> see <#7> and <@&3>! <:wave:1>",
			"author": {"username": "robin_username"},
			"mentions": [{"id": "42", "username": "riley", "global_name": "Riley"}],
			"attachments": []
		});
		let preview = preview_from_rest(&value).unwrap();
		assert_eq!(preview.text, "hi @Riley see #channel and @role! :wave:");
		assert!(!preview.text.contains("<@") && !preview.text.contains("42"));
	}

}
