//! Deterministic offline demo mode (`--demo` / `VICORD_DEMO=1`).
//!
//! Serves fixture data over the exact same framed bridge protocol as the real helper, with no
//! network, login or Discord credentials: fake account "Nazar", two servers, five DM/group rows,
//! friends, channels with markdown/mention/reply/attachment messages, generated avatar/icon
//! images, simulated calls with a quiet PCM tone, and timed/toast triggers for previews.
use crate::{
	protocol::{self, Output},
	viewmodel::strip_custom_emoji,
};
use serde_json::{Value, json};
use std::{
	sync::mpsc::Receiver,
	time::{Duration, Instant},
};

const OWN_ID: &str = "100000000000000001";
const OWN_NAME: &str = "Nazar";
const DM_ALEX: &str = "200000000000000001";
const DM_GROUP: &str = "200000000000000002";
const DM_SAM: &str = "200000000000000003";
const DM_MIA: &str = "200000000000000004";
const DM_WORK: &str = "200000000000000005";
const GUILD_NEON: &str = "300000000000000001";
const GUILD_OWLS: &str = "300000000000000002";
const CH_GENERAL: &str = "400000000000000001";
const CH_CLIPS: &str = "400000000000000002";
const CH_LOUNGE: &str = "400000000000000003";
const CH_RACING: &str = "400000000000000004";
const CH_WELCOME: &str = "400000000000000011";
const CH_MEMES: &str = "400000000000000012";
const CH_CHILL: &str = "400000000000000013";

const IMG_NAZAR: u32 = 1;
const IMG_ALEX: u32 = 2;
const IMG_SAM: u32 = 3;
const IMG_MIA: u32 = 4;
const IMG_JO: u32 = 5;
const IMG_RILEY: u32 = 6;
const IMG_NEON: u32 = 7;
const IMG_OWLS: u32 = 8;
const IMG_GROUP: u32 = 9;
const IMG_PHOTO: u32 = 10;
const IMG_GIF: u32 = 11;
// Lazy server custom emoji image ids, served only on `image_need` (never at startup).
const IMG_EMOJI_NEON_PARTY: u32 = 12;
const IMG_EMOJI_NEON_WAVE: u32 = 13;
const IMG_EMOJI_OWLS_HOOT: u32 = 14;
const EMOJI_NEON_PARTY_ID: &str = "900000000000000001";
const EMOJI_NEON_WAVE_ID: &str = "900000000000000002";
const EMOJI_OWLS_HOOT_ID: &str = "900000000000000003";
const PHOTO_W: u16 = 240;
const PHOTO_H: u16 = 160;
const GIF_W: u16 = 120;
const GIF_H: u16 = 90;
const GIF_DELAY_MS: u16 = 120;
const GIF_FRAME_COLORS: [[u8; 3]; 4] = [
	[0xf2, 0x3f, 0x43],
	[0x58, 0x65, 0xf2],
	[0x23, 0xa5, 0x59],
	[0xfe, 0xe7, 0x5c],
];

#[derive(Clone)]
struct DemoUser {
	id: &'static str,
	name: &'static str,
	image: u32,
	status: &'static str,
	activity: &'static str,
	color: u32,
}

const USERS: &[DemoUser] = &[
	DemoUser { id: OWN_ID, name: OWN_NAME, image: IMG_NAZAR, status: "online", activity: "", color: 0 },
	DemoUser { id: DM_ALEX, name: "Alex", image: IMG_ALEX, status: "online", activity: "Playing GTA VI", color: 0 },
	DemoUser { id: "500000000000000003", name: "Sam", image: IMG_SAM, status: "idle", activity: "Listening to music", color: 0 },
	DemoUser { id: "500000000000000004", name: "Mia", image: IMG_MIA, status: "dnd", activity: "", color: 0 },
	DemoUser { id: "500000000000000005", name: "Jo", image: IMG_JO, status: "online", activity: "In voice", color: 0 },
	DemoUser { id: "500000000000000006", name: "Riley", image: IMG_RILEY, status: "offline", activity: "", color: 0 },
];

fn user_by_name(name: &str) -> DemoUser {
	USERS
		.iter()
		.find(|user| user.name == name)
		.cloned()
		.unwrap_or_else(|| USERS[0].clone())
}

#[derive(Clone, Copy)]
struct DemoEmoji {
	id: &'static str,
	name: &'static str,
	animated: bool,
	image: u32,
}

const NEON_EMOJIS: &[DemoEmoji] = &[
	DemoEmoji {
		id: EMOJI_NEON_PARTY_ID,
		name: "neon_party",
		animated: true,
		image: IMG_EMOJI_NEON_PARTY,
	},
	DemoEmoji {
		id: EMOJI_NEON_WAVE_ID,
		name: "neon_wave",
		animated: false,
		image: IMG_EMOJI_NEON_WAVE,
	},
];

const OWLS_EMOJIS: &[DemoEmoji] = &[DemoEmoji {
	id: EMOJI_OWLS_HOOT_ID,
	name: "owl_hoot",
	animated: false,
	image: IMG_EMOJI_OWLS_HOOT,
}];

fn demo_guild_emojis(guild_id: &str) -> &'static [DemoEmoji] {
	match guild_id {
		GUILD_NEON => NEON_EMOJIS,
		GUILD_OWLS => OWLS_EMOJIS,
		_ => &[],
	}
}

fn demo_find_emoji(id: &str) -> Option<&'static DemoEmoji> {
	NEON_EMOJIS
		.iter()
		.chain(OWLS_EMOJIS.iter())
		.find(|emoji| emoji.id == id)
}

fn demo_emoji_json(emoji: &DemoEmoji) -> Value {
	json!({
		"id": emoji.id,
		"name": emoji.name,
		"animated": emoji.animated,
		"image": emoji.image,
	})
}

fn demo_guild_emoji_list(guild_id: &str) -> Vec<Value> {
	demo_guild_emojis(guild_id)
		.iter()
		.map(demo_emoji_json)
		.collect()
}

fn demo_custom_emojis(text: &str) -> Vec<Value> {
	let mut seen: Vec<String> = Vec::new();
	let mut out = Vec::new();
	for tag in crate::viewmodel::parse_custom_emoji_tags(text) {
		let id = tag.id.to_string();
		if seen.contains(&id) {
			continue;
		}
		seen.push(id.clone());
		let catalog = demo_find_emoji(&id);
		let animated = tag.animated || catalog.is_some_and(|emoji| emoji.animated);
		let image = catalog.map(|emoji| emoji.image).unwrap_or(0);
		out.push(json!({
			"id": id,
			"name": tag.name,
			"animated": animated,
			"image": image,
		}));
	}
	out
}

fn demo_preview_text(text: &str, max: usize) -> String {
	let stripped = strip_custom_emoji(text);
	let collapsed = stripped.split_whitespace().collect::<Vec<_>>().join(" ");
	crate::viewmodel::truncate_chars(&collapsed, max)
}

fn parse_demo_id(value: &Value) -> Option<u64> {
	match value {
		Value::String(text) => text.trim().parse::<u64>().ok().filter(|id| *id != 0),
		Value::Number(number) => number.as_u64().filter(|id| *id != 0),
		_ => None,
	}
}

#[derive(Clone)]
struct DemoReaction {
	emoji_id: Option<String>,
	emoji_name: Option<String>,
	count: u32,
	me: bool,
	me_burst: bool,
	image: u32,
	animated: bool,
}

impl DemoReaction {
	fn json(&self) -> Value {
		json!({
			"emoji": {
				"id": self.emoji_id.as_deref(),
				"name": self.emoji_name.as_deref(),
			},
			"count": self.count,
			"me": self.me,
			"me_burst": self.me_burst,
			"image": self.image,
			"animated": self.animated,
		})
	}
}

fn unicode_reaction(name: &str, count: u32, me: bool) -> DemoReaction {
	DemoReaction {
		emoji_id: None,
		emoji_name: Some(name.to_owned()),
		count,
		me,
		me_burst: false,
		image: 0,
		animated: false,
	}
}

fn custom_demo_reaction(emoji: &DemoEmoji, count: u32, me: bool) -> DemoReaction {
	DemoReaction {
		emoji_id: Some(emoji.id.to_owned()),
		emoji_name: Some(emoji.name.to_owned()),
		count,
		me,
		me_burst: false,
		image: emoji.image,
		animated: emoji.animated,
	}
}

fn toggle_demo_reaction(
	message: &mut DemoMessage,
	emoji_id: Option<&str>,
	name: &str,
	add: bool,
	catalog: Option<&DemoEmoji>,
) {
	let matches = |reaction: &DemoReaction| match emoji_id {
		Some(id) => reaction.emoji_id.as_deref() == Some(id),
		None => reaction.emoji_id.is_none() && reaction.emoji_name.as_deref() == Some(name),
	};
	if let Some(index) = message.reactions.iter().position(matches) {
		let remove = {
			let reaction = &mut message.reactions[index];
			if add {
				if !reaction.me {
					reaction.count = reaction.count.saturating_add(1);
					reaction.me = true;
				}
				if reaction.emoji_name.is_none() {
					reaction.emoji_name = Some(name.to_owned());
				}
			} else if reaction.me {
				reaction.count = reaction.count.saturating_sub(1);
				reaction.me = false;
			}
			reaction.count == 0
		};
		if remove {
			message.reactions.remove(index);
		}
	} else if add {
		let (image, animated) = catalog
			.map(|emoji| (emoji.image, emoji.animated))
			.unwrap_or((0, false));
		message.reactions.push(DemoReaction {
			emoji_id: emoji_id.map(str::to_owned),
			emoji_name: Some(name.to_owned()),
			count: 1,
			me: true,
			me_burst: false,
			image,
			animated,
		});
	}
}

#[derive(Clone)]
struct DemoMessage {
	id: u64,
	author: String,
	author_id: String,
	image: u32,
	time: String,
	text: String,
	own: bool,
	system: bool,
	mentions: Vec<String>,
	reply: String,
	attachment: String,
	media: Vec<Value>,
	edited: bool,
	reactions: Vec<DemoReaction>,
	reply_id: Option<String>,
	reply_text: String,
	reply_deleted: bool,
	forwarded: bool,
	forwarded_from: String,
	custom_emojis: Vec<Value>,
}

impl DemoMessage {
	fn json(&self) -> Value {
		json!({
			"id": self.id.to_string(),
			"author": self.author,
			"author_id": self.author_id,
			"avatar": self.image,
			"color": 0,
			"time": self.time,
			"text": self.text,
			"own": self.own,
			"system": self.system,
			"mentions": self.mentions,
			"reply": self.reply,
			"reply_id": self.reply_id,
			"reply_text": self.reply_text,
			"reply_deleted": self.reply_deleted,
			"attachment": self.attachment,
			"media": self.media,
			"edited": self.edited,
			"reactions": self.reactions.iter().map(DemoReaction::json).collect::<Vec<_>>(),
			"forwarded": self.forwarded,
			"forwarded_from": self.forwarded_from,
			"custom_emojis": self.custom_emojis,
		})
	}
}

#[derive(Clone)]
struct DemoDm {
	id: &'static str,
	name: &'static str,
	is_group: bool,
	icon: u32,
	status: &'static str,
	recipients: Vec<&'static str>,
	preview: String,
	time: String,
	unread: u32,
	mention: bool,
	messages: Vec<DemoMessage>,
	older: Vec<DemoMessage>,
	older_loaded: bool,
}

#[derive(Clone)]
struct DemoGuildChannel {
	id: &'static str,
	name: &'static str,
	kind: &'static str,
	unread: u32,
	mention: bool,
	members: Vec<&'static str>,
	messages: Vec<DemoMessage>,
	has_older: bool,
}

struct DemoGuild {
	id: &'static str,
	name: &'static str,
	icon: u32,
	channels: Vec<DemoGuildChannel>,
}

struct DemoCall {
	state: &'static str,
	kind: &'static str,
	id: String,
	title: String,
	subtitle: String,
	guild: String,
	channel: String,
	participants: Vec<String>,
	avatar: u32,
	started_at: u64,
	muted: bool,
	privacy_code: String,
}

impl DemoCall {
	fn idle(muted: bool) -> Self {
		Self {
			state: "idle",
			kind: "none",
			id: String::new(),
			title: String::new(),
			subtitle: String::new(),
			guild: String::new(),
			channel: String::new(),
			participants: Vec::new(),
			avatar: 0,
			started_at: 0,
			muted,
			privacy_code: String::new(),
		}
	}

	fn json(&self) -> Value {
		json!({
			"state": self.state,
			"kind": self.kind,
			"id": self.id,
			"title": self.title,
			"subtitle": self.subtitle,
			"guild": self.guild,
			"channel": self.channel,
			"participants": self.participants,
			"avatar": self.avatar,
			"started_at": self.started_at,
			"muted": self.muted,
			"privacy_code": self.privacy_code,
		})
	}
}

#[derive(Clone)]
enum View {
	Dms,
	Friends,
	Guild(&'static str),
	Channel(String),
	/// Phone app closed in the demo UI: no conversation on screen.
	Closed,
}

struct PendingCall {
	at: Instant,
	stage: u8, // 1 = send connecting, 2 = send connected
}

pub struct Demo {
	output: Output,
	online: bool,
	dms: Vec<DemoDm>,
	guilds: Vec<DemoGuild>,
	call: DemoCall,
	view: View,
	images: Vec<(u32, u16, u16, Vec<u8>)>,
	animations: Vec<(u32, u16, u16, Vec<u16>, Vec<u8>)>,
	emoji_images: Vec<(u32, u16, u16, Vec<u8>)>,
	next_message: u64,
	started: Instant,
	timed_dm: bool,
	timed_call: bool,
	timed_mention: bool,
	pending_call: Option<PendingCall>,
	auto_replies: Vec<(Instant, String, DemoMessage)>,
	login_sequence: Option<(Instant, u8)>,
	reconnect_at: Option<(Instant, bool)>,
	pcm_next: Instant,
	pcm_phase: f64,
}

fn format_now(offset_minutes: i64) -> String {
	let now_ms = std::time::SystemTime::now()
		.duration_since(std::time::UNIX_EPOCH)
		.unwrap_or_default()
		.as_millis() as i64;
	crate::viewmodel::format_time_ms(now_ms - offset_minutes * 60_000)
}

fn snowflake(now_ms: u64, sequence: u64) -> u64 {
	(((now_ms.saturating_sub(crate::viewmodel::DISCORD_EPOCH_MS as u64)) << 22) | (sequence & 0x3f_ffff)).max(1)
}

fn message(
	id: u64,
	author: &str,
	offset_minutes: i64,
	text: &str,
	own: bool,
	mentions: Vec<String>,
	reply: &str,
	attachment: &str,
) -> DemoMessage {
	let user = user_by_name(author);
	DemoMessage {
		id,
		author: user.name.to_owned(),
		author_id: user.id.to_owned(),
		image: user.image,
		time: format_now(offset_minutes),
		text: text.to_owned(),
		own,
		system: false,
		mentions,
		reply: reply.to_owned(),
		attachment: attachment.to_owned(),
		media: Vec::new(),
		edited: false,
		reactions: Vec::new(),
		reply_id: None,
		reply_text: String::new(),
		reply_deleted: false,
		forwarded: false,
		forwarded_from: String::new(),
		custom_emojis: demo_custom_emojis(text),
	}
}

/// Twelve fixture messages demonstrating bold, italic, inline code, code block, mention, reply,
/// inline photo/GIF media, attachment placeholders and Unicode emoji.
fn seed_messages(base: u64, peer: &str) -> Vec<DemoMessage> {
	let mut photo = message(base + 7, peer, 32, "and a pic from last night", false, vec![], "", "");
	photo.media.push(json!({
		"id": IMG_PHOTO,
		"kind": "photo",
		"width": PHOTO_W,
		"height": PHOTO_H,
	}));
	let mut gif = message(base + 9, peer, 26, "look at this", false, vec![], "", "");
	gif.media.push(json!({
		"id": IMG_GIF,
		"kind": "gif",
		"width": GIF_W,
		"height": GIF_H,
	}));
	let mut messages = vec![
		message(base + 1, peer, 46, "hey! are you free tonight? 🎮", false, vec![], "", ""),
		message(base + 2, OWN_NAME, 45, "yeah, after 8", true, vec![], "", ""),
		message(base + 3, peer, 42, "**perfect** — I'll set up the lobby", false, vec![], "", ""),
		message(base + 4, OWN_NAME, 41, "sounds *great* 👍", true, vec![], "", ""),
		message(base + 5, peer, 38, "try `/join` in the console, then `ready`", false, vec![], "", ""),
		message(base + 6, OWN_NAME, 35, "on my way 🚗", true, vec![], peer, ""),
		photo,
		message(
			base + 8,
			peer,
			28,
			"See you in the lobby!\n```\nmap: neon\nmode: race\n```",
			false,
			vec![format!("@{OWN_NAME}")],
			"",
			"",
		),
		gif,
		message(base + 10, peer, 24, "", false, vec![], "", "[video]"),
		message(base + 11, peer, 22, "", false, vec![], "", "[file]"),
	];
	// Revision 18 fixtures: Unicode + custom reactions, reply preview, forwarded origin,
	// and custom emoji tags with lazy image metadata.
	if let Some(first) = messages.get_mut(0) {
		first.reactions = vec![
			unicode_reaction("👍", 2, true),
			unicode_reaction("🔥", 1, false),
		];
	}
	if let Some(third) = messages.get_mut(2) {
		third.reactions = vec![
			custom_demo_reaction(&NEON_EMOJIS[0], 3, false),
			unicode_reaction("😂", 1, true),
		];
	}
	if let Some(reply) = messages.get_mut(5) {
		reply.reply_id = Some((base + 5).to_string());
		reply.reply_text = demo_preview_text(
			"try `/join` in the console, then `ready`",
			crate::viewmodel::REPLY_PREVIEW_MAX_CHARS,
		);
		reply.reply_deleted = false;
	}
	let custom_text = format!(
		"server emoji test <:neon_wave:{EMOJI_NEON_WAVE_ID}> and <a:neon_party:{EMOJI_NEON_PARTY_ID}>"
	);
	messages.push(message(
		base + 12,
		peer,
		20,
		&custom_text,
		false,
		vec![],
		"",
		"",
	));
	let mut forwarded = message(
		base + 13,
		peer,
		18,
		"Forwarded: race night starts at 9 🏁",
		false,
		vec![],
		"",
		"",
	);
	forwarded.forwarded = true;
	forwarded.forwarded_from = "#announcements".into();
	messages.push(forwarded);
	messages
}

fn seed_older(base: u64, peer: &str) -> Vec<DemoMessage> {
	vec![
		message(base + 101, peer, 180, "morning! ☕", false, vec![], "", ""),
		message(base + 102, OWN_NAME, 175, "morning", true, vec![], "", ""),
		message(base + 103, peer, 160, "did you see the patch notes?", false, vec![], "", ""),
		message(base + 104, OWN_NAME, 158, "not yet, link?", true, vec![], "", ""),
		message(base + 105, peer, 155, "https://example.com/patch — *huge* changes", false, vec![], "", ""),
	]
}

fn demo_gradients() -> Vec<(u32, u16, u16, Vec<u8>)> {
	let palette: [(u32, [u8; 3], [u8; 3]); 9] = [
		(IMG_NAZAR, [0x58, 0x65, 0xf2], [0x1e, 0x1f, 0x22]),
		(IMG_ALEX, [0xeb, 0x45, 0x9b], [0x3b, 0x1d, 0x3a]),
		(IMG_SAM, [0x23, 0xa5, 0x59], [0x14, 0x33, 0x26]),
		(IMG_MIA, [0xfe, 0xe7, 0x5c], [0x4a, 0x3a, 0x12]),
		(IMG_JO, [0xf9, 0xa8, 0x4b], [0x47, 0x2e, 0x16]),
		(IMG_RILEY, [0x99, 0xa1, 0xab], [0x2b, 0x2d, 0x31]),
		(IMG_NEON, [0x8b, 0x5c, 0xf6], [0x14, 0x1a, 0x3a]),
		(IMG_OWLS, [0x14, 0xb8, 0xa6], [0x0d, 0x2c, 0x33]),
		(IMG_GROUP, [0xf2, 0x3f, 0x43], [0x3d, 0x16, 0x19]),
	];
	palette
		.into_iter()
		.map(|(id, top, bottom)| {
			let size: u16 = 48;
			let mut rgba = Vec::with_capacity(48 * 48 * 4);
			for y in 0..48u32 {
				let t = y as f32 / 47.0;
				let r = (top[0] as f32 * (1.0 - t) + bottom[0] as f32 * t) as u8;
				let g = (top[1] as f32 * (1.0 - t) + bottom[1] as f32 * t) as u8;
				let b = (top[2] as f32 * (1.0 - t) + bottom[2] as f32 * t) as u8;
				for x in 0..48u32 {
					// Simple initial-like white mark: a soft diagonal band.
					let mark = (x as i32 - y as i32).abs() < 3 && (8..40).contains(&x) && (8..40).contains(&y);
					if mark {
						rgba.extend_from_slice(&[255, 255, 255, 255]);
					} else {
						rgba.extend_from_slice(&[r, g, b, 255]);
					}
				}
			}
			(id, size, size, rgba)
		})
		.collect()
}

fn demo_photo() -> (u32, u16, u16, Vec<u8>) {
	let width = PHOTO_W as u32;
	let height = PHOTO_H as u32;
	let mut rgba = Vec::with_capacity((width * height * 4) as usize);
	for y in 0..height {
		for x in 0..width {
			let r = (x * 255 / (width - 1)) as u8;
			let g = (y * 255 / (height - 1)) as u8;
			let b = if ((x / 24) + (y / 24)) % 2 == 0 { 210 } else { 70 };
			rgba.extend_from_slice(&[r, g, b, 255]);
		}
	}
	(IMG_PHOTO, PHOTO_W, PHOTO_H, rgba)
}

fn demo_animation() -> (u32, u16, u16, Vec<u16>, Vec<u8>) {
	let width = GIF_W as u32;
	let height = GIF_H as u32;
	let frame_len = (width * height * 4) as usize;
	let mut frames_rgba = Vec::with_capacity(frame_len * GIF_FRAME_COLORS.len());
	for (frame_index, color) in GIF_FRAME_COLORS.iter().enumerate() {
		for y in 0..height {
			for x in 0..width {
				let stripe = ((x + y + frame_index as u32 * 10) / 10) % 2 == 0;
				let shade = if stripe { 255u16 } else { 150u16 };
				frames_rgba.extend_from_slice(&[
					(color[0] as u16 * shade / 255) as u8,
					(color[1] as u16 * shade / 255) as u8,
					(color[2] as u16 * shade / 255) as u8,
					255,
				]);
			}
		}
	}
	(
		IMG_GIF,
		GIF_W,
		GIF_H,
		vec![GIF_DELAY_MS; GIF_FRAME_COLORS.len()],
		frames_rgba,
	)
}

/// Deterministic 48x48 static frames for the demo custom emojis (also the first frame for the
/// animated demo emoji). They are served lazily on `image_need`, never in the startup burst.
fn demo_emoji_frames() -> Vec<(u32, u16, u16, Vec<u8>)> {
	let palette = [
		(IMG_EMOJI_NEON_PARTY, [0xf2, 0x3f, 0x43]),
		(IMG_EMOJI_NEON_WAVE, [0x58, 0x65, 0xf2]),
		(IMG_EMOJI_OWLS_HOOT, [0x14, 0xb8, 0xa6]),
	];
	palette
		.into_iter()
		.map(|(id, color)| {
			let size = 48u32;
			let mut rgba = Vec::with_capacity((size * size * 4) as usize);
			for y in 0..size {
				for x in 0..size {
					let dx = x as i32 - 24;
					let dy = y as i32 - 24;
					if dx * dx + dy * dy <= 22 * 22 {
						let shade = 180 + ((x + y) % 48) as u8 * 75 / 48;
						rgba.extend_from_slice(&[
							(color[0] as u16 * shade as u16 / 255) as u8,
							(color[1] as u16 * shade as u16 / 255) as u8,
							(color[2] as u16 * shade as u16 / 255) as u8,
							255,
						]);
					} else {
						rgba.extend_from_slice(&[0, 0, 0, 0]);
					}
				}
			}
			(id, size as u16, size as u16, rgba)
		})
		.collect()
}

impl Demo {
	pub fn new(output: Output) -> Self {
		let now_ms = std::time::SystemTime::now()
			.duration_since(std::time::UNIX_EPOCH)
			.unwrap_or_default()
			.as_millis() as u64;
		let dms = vec![
			DemoDm {
				id: DM_ALEX,
				name: "Alex",
				is_group: false,
				icon: IMG_ALEX,
				status: "online",
				recipients: vec![DM_ALEX],
				preview: "See you in the lobby!".into(),
				time: format_now(28),
				unread: 2,
				mention: false,
				messages: seed_messages(1000, "Alex"),
				older: seed_older(1000, "Alex"),
				older_loaded: false,
			},
			DemoDm {
				id: DM_GROUP,
				name: "Game Night",
				is_group: true,
				icon: IMG_GROUP,
				status: "",
				recipients: vec![DM_ALEX, "500000000000000003", "500000000000000005", "500000000000000004"],
				preview: "Sam: bringing snacks 🍕".into(),
				time: format_now(52),
				unread: 1,
				mention: false,
				messages: seed_messages(2000, "Sam"),
				older: Vec::new(),
				older_loaded: true,
			},
			DemoDm {
				id: DM_SAM,
				name: "Sam",
				is_group: false,
				icon: IMG_SAM,
				status: "idle",
				recipients: vec!["500000000000000003"],
				preview: "did you see the new trailer?".into(),
				time: format_now(75),
				unread: 0,
				mention: false,
				messages: seed_messages(3000, "Sam"),
				older: seed_older(3000, "Sam"),
				older_loaded: false,
			},
			DemoDm {
				id: DM_MIA,
				name: "Mia",
				is_group: false,
				icon: IMG_MIA,
				status: "dnd",
				recipients: vec!["500000000000000004"],
				preview: "[image]".into(),
				time: format_now(110),
				unread: 0,
				mention: false,
				messages: seed_messages(4000, "Mia"),
				older: Vec::new(),
				older_loaded: true,
			},
			DemoDm {
				id: DM_WORK,
				name: "Work Crew",
				is_group: true,
				icon: IMG_JO,
				status: "",
				recipients: vec!["500000000000000005", DM_ALEX, "500000000000000004"],
				preview: "Jo: meeting moved to 3".into(),
				time: format_now(150),
				unread: 0,
				mention: false,
				messages: seed_messages(5000, "Jo"),
				older: Vec::new(),
				older_loaded: true,
			},
		];
		let guilds = vec![
			DemoGuild {
				id: GUILD_NEON,
				name: "Neon Riders",
				icon: IMG_NEON,
				channels: vec![
					DemoGuildChannel { id: "cat1", name: "TEXT CHANNELS", kind: "category", unread: 0, mention: false, members: vec![], messages: vec![], has_older: false },
					DemoGuildChannel { id: CH_GENERAL, name: "general", kind: "text", unread: 0, mention: false, members: vec![], messages: seed_messages(6000, "Alex"), has_older: true },
					DemoGuildChannel { id: CH_CLIPS, name: "clips", kind: "text", unread: 2, mention: false, members: vec![], messages: seed_messages(6100, "Sam"), has_older: false },
					DemoGuildChannel { id: "cat2", name: "VOICE CHANNELS", kind: "category", unread: 0, mention: false, members: vec![], messages: vec![], has_older: false },
					DemoGuildChannel { id: CH_LOUNGE, name: "Lounge", kind: "voice", unread: 0, mention: false, members: vec!["Alex", "Sam"], messages: vec![], has_older: false },
					DemoGuildChannel { id: CH_RACING, name: "Racing", kind: "voice", unread: 0, mention: false, members: vec![], messages: vec![], has_older: false },
				],
			},
			DemoGuild {
				id: GUILD_OWLS,
				name: "Night Owls",
				icon: IMG_OWLS,
				channels: vec![
					DemoGuildChannel { id: "cat3", name: "LOUNGE", kind: "category", unread: 0, mention: false, members: vec![], messages: vec![], has_older: false },
					DemoGuildChannel { id: CH_WELCOME, name: "welcome", kind: "text", unread: 0, mention: false, members: vec![], messages: seed_messages(7000, "Mia"), has_older: false },
					DemoGuildChannel { id: CH_MEMES, name: "memes", kind: "text", unread: 0, mention: false, members: vec![], messages: seed_messages(7100, "Jo"), has_older: false },
					DemoGuildChannel { id: CH_CHILL, name: "Chill VC", kind: "voice", unread: 0, mention: false, members: vec!["Mia"], messages: vec![], has_older: false },
				],
			},
		];
		let now = Instant::now();
		let mut images = demo_gradients();
		images.push(demo_photo());
		Self {
			output,
			online: true,
			dms,
			guilds,
			call: DemoCall::idle(false),
			view: View::Dms,
			images,
			animations: vec![demo_animation()],
			emoji_images: demo_emoji_frames(),
			next_message: snowflake(now_ms, 1),
			started: now,
			timed_dm: false,
			timed_call: false,
			timed_mention: false,
			pending_call: None,
			auto_replies: Vec::new(),
			login_sequence: None,
			reconnect_at: None,
			pcm_next: now,
			pcm_phase: 0.0,
		}
	}

	pub fn run(mut self, rx: Receiver<crate::app::AppMsg>) {
		self.output.send_json(&protocol::hello_ok());
		self.send_startup();
		loop {
			match rx.recv_timeout(Duration::from_millis(5)) {
				Ok(crate::app::AppMsg::StdinClosed) => break,
				Ok(crate::app::AppMsg::Mod(value)) => self.handle(value),
				Ok(_) => {}
				Err(std::sync::mpsc::RecvTimeoutError::Timeout) => {}
				Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => break,
			}
			self.tick();
		}
	}

	fn send_startup(&self) {
		self.emit_status();
		for (id, width, height, rgba) in &self.images {
			self.output.send_image(*id, *width, *height, rgba);
		}
		for (id, width, height, durations, frames_rgba) in &self.animations {
			self.output
				.send_animation(*id, *width, *height, durations, frames_rgba);
		}
		self.emit_call();
		self.emit_unread();
	}

	fn emit_status(&self) {
		if self.online {
			let user = user_by_name(OWN_NAME);
			self.output.send_json(&json!({
				"t": "status",
				"state": "online",
				"reason": "",
				"account": {
					"id": user.id,
					"name": "nazar",
					"display": user.name,
					"avatar": user.image,
					"status": "online",
					"color": 0,
				},
			}));
		} else {
			self.output.send_json(&json!({"t": "status", "state": "signed_out", "reason": ""}));
		}
	}

	fn emit_login(&self, state: &str, url: &str, message: &str) {
		self.output
			.send_json(&json!({"t": "login", "state": state, "url": url, "message": message}));
	}

	fn emit_error(&self, message: &str) {
		self.output
			.send_json(&json!({"t": "error", "message": message}));
	}

	fn emit_call(&self) {
		let mut value = self.call.json();
		value["t"] = json!("call");
		self.output.send_json(&value);
	}

	fn emit_notify(
		&self,
		kind: &str,
		title: &str,
		text: &str,
		duration_ms: u32,
		channel: &str,
		avatar: u32,
	) {
		let title = crate::emoji_text::to_shortcodes(title);
		let text = crate::emoji_text::to_shortcodes(text);
		self.output.send_json(&json!({
			"t": "notify",
			"kind": kind,
			"title": crate::viewmodel::truncate_chars(&title, 200),
			"text": crate::viewmodel::truncate_chars(&text, 200),
			"duration_ms": duration_ms,
			"channel": channel,
			"avatar": avatar,
		}));
	}

	fn total_unread(&self) -> u32 {
		let mut total = 0u32;
		for dm in &self.dms {
			total = total.saturating_add(dm.unread);
		}
		for guild in &self.guilds {
			for channel in &guild.channels {
				total = total.saturating_add(channel.unread);
			}
		}
		total
	}

	fn emit_unread(&self) {
		self.output
			.send_json(&json!({"t": "unread", "total": self.total_unread()}));
	}

	fn dm_row(&self, dm: &DemoDm) -> Value {
		json!({
			"id": dm.id,
			"name": dm.name,
			"is_group": dm.is_group,
			"icon": dm.icon,
			"color": 0,
			"status": dm.status,
			"preview": dm.preview,
			"time": dm.time,
			"unread": dm.unread,
			"mention": dm.mention,
		})
	}

	fn emit_dms_home(&self) {
		let dm_unread: u32 = self.dms.iter().map(|dm| dm.unread).sum();
		let servers: Vec<Value> = self
			.guilds
			.iter()
			.map(|guild| {
				let unread: u32 = guild.channels.iter().map(|channel| channel.unread).sum();
				let mention = guild.channels.iter().any(|channel| channel.mention);
				let voice_active = guild.channels.iter().any(|channel| {
					channel.kind == "voice"
						&& (!channel.members.is_empty() || self.guild_call_here(channel.id))
				});
				json!({
					"id": guild.id,
					"name": guild.name,
					"icon": guild.icon,
					"color": 0,
					"unread": unread,
					"mention": mention,
					"voice_active": voice_active,
				})
			})
			.collect();
		self.output.send_json(&json!({
			"t": "dms_home",
			"you": {
				"id": OWN_ID,
				"name": "nazar",
				"display": OWN_NAME,
				"avatar": IMG_NAZAR,
				"status": "online",
				"unread": dm_unread,
			},
			"servers": servers,
			"items": self.dms.iter().map(|dm| self.dm_row(dm)).collect::<Vec<_>>(),
		}));
	}

	fn emit_friends(&self) {
		let items: Vec<Value> = USERS
			.iter()
			.filter(|user| user.id != OWN_ID)
			.map(|user| {
				json!({
					"id": user.id,
					"name": user.name,
					"avatar": user.image,
					"status": user.status,
					"activity": user.activity,
				})
			})
			.collect();
		self.output
			.send_json(&json!({"t": "friends", "items": items}));
	}

	fn guild_call_here(&self, channel: &str) -> bool {
		self.call.kind == "guild"
			&& self.call.id == channel
			&& matches!(self.call.state, "connecting" | "connected")
	}

	fn emit_guild(&self, guild_id: &str) {
		let Some(guild) = self.guilds.iter().find(|guild| guild.id == guild_id) else {
			self.emit_error("That server is not available.");
			return;
		};
		let channels: Vec<Value> = guild
			.channels
			.iter()
			.map(|channel| {
				let mut members: Vec<String> =
					channel.members.iter().map(|name| (*name).to_owned()).collect();
				if channel.kind == "voice" && self.guild_call_here(channel.id) {
					members.push(OWN_NAME.to_owned());
				}
				let member_details: Vec<Value> = if channel.kind == "voice" {
					members
						.iter()
						.map(|name| {
							let avatar = USERS
								.iter()
								.find(|user| user.name == name)
								.map(|user| user.image)
								.unwrap_or(0);
							json!({"name": name, "avatar": avatar})
						})
						.collect()
				} else {
					Vec::new()
				};
				json!({
					"id": channel.id,
					"name": channel.name,
					"type": channel.kind,
					"unread": channel.unread,
					"mention": channel.mention,
					"members": members,
					"member_details": member_details,
				})
			})
			.collect();
		self.output.send_json(&json!({
			"t": "guild",
			"id": guild.id,
			"name": guild.name,
			"icon": guild.icon,
			"color": 0,
			"channels": channels,
		}));
	}

	fn channel_call_json(&self, channel_id: &str) -> Option<Value> {
		if self.call.state != "idle" && self.call.id == channel_id {
			Some(self.call.json())
		} else {
			None
		}
	}

	fn emit_dm_channel(&self, dm: &DemoDm) {
		let mut value = json!({
			"t": "channel",
			"kind": if dm.is_group { "group" } else { "dm" },
			"id": dm.id,
			"title": dm.name,
			"subtitle": if dm.is_group { format!("{} people", dm.recipients.len() + 1) } else { String::new() },
			"icon": dm.icon,
			"color": 0,
			"voice_members": [],
			"can_call": true,
			"messages": dm.messages.iter().map(DemoMessage::json).collect::<Vec<_>>(),
			"typing": [],
			"has_more": !dm.older_loaded && !dm.older.is_empty(),
			"unread": dm.unread,
			"emojis": [],
		});
		if let Some(call) = self.channel_call_json(dm.id) {
			value["call"] = call;
		}
		self.output.send_json(&value);
	}

	fn emit_guild_channel(&self, guild: &DemoGuild, channel: &DemoGuildChannel) {
		let mut members: Vec<String> = channel.members.iter().map(|name| (*name).to_owned()).collect();
		if channel.kind == "voice" && self.guild_call_here(channel.id) {
			members.push(OWN_NAME.to_owned());
		}
		let typing: Vec<&str> = if channel.kind == "text" && channel.id == CH_GENERAL {
			Vec::new()
		} else {
			Vec::new()
		};
		let emojis = if matches!(channel.kind, "text" | "voice") {
			demo_guild_emoji_list(guild.id)
		} else {
			Vec::new()
		};
		let mut value = json!({
			"t": "channel",
			"kind": if channel.kind == "voice" { "voice" } else { "text" },
			"id": channel.id,
			"title": channel.name,
			"subtitle": guild.name,
			"icon": guild.icon,
			"color": 0,
			"voice_members": members,
			"can_call": false,
			"messages": channel.messages.iter().map(DemoMessage::json).collect::<Vec<_>>(),
			"typing": typing,
			"has_more": channel.has_older,
			"unread": channel.unread,
			"emojis": emojis,
		});
		if let Some(call) = self.channel_call_json(channel.id) {
			value["call"] = call;
		}
		self.output.send_json(&value);
	}

	fn emit_channel(&self, channel_id: &str) {
		if let Some(dm) = self.dms.iter().find(|dm| dm.id == channel_id) {
			self.emit_dm_channel(dm);
			return;
		}
		for guild in &self.guilds {
			if let Some(channel) = guild.channels.iter().find(|channel| channel.id == channel_id) {
				self.emit_guild_channel(guild, channel);
				return;
			}
		}
		self.emit_error("That conversation is not available.");
	}

	fn emit_current_view(&self) {
		match &self.view {
			View::Dms => self.emit_dms_home(),
			View::Friends => self.emit_friends(),
			View::Guild(id) => self.emit_guild(id),
			View::Channel(id) => self.emit_channel(id),
			View::Closed => {}
		}
	}

	fn mark_channel_read(&mut self, channel_id: &str) {
		let mut changed = false;
		if let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == channel_id) {
			if dm.unread != 0 {
				dm.unread = 0;
				changed = true;
			}
			dm.mention = false;
		}
		for guild in &mut self.guilds {
			if let Some(channel) = guild.channels.iter_mut().find(|channel| channel.id == channel_id) {
				if channel.unread != 0 {
					channel.unread = 0;
					changed = true;
				}
				channel.mention = false;
			}
		}
		if changed {
			self.emit_unread();
		}
	}

	fn handle(&mut self, value: Value) {
		let kind = value["t"].as_str().unwrap_or("");
		match kind {
			"hello" => {}
			"ping" => self.output.send_json(&json!({"t": "pong"})),
			"open" => {
				let view = value["view"].as_str().unwrap_or("");
				let id = value["id"].as_str().unwrap_or("").to_owned();
				match view {
					"dms" => {
						self.view = View::Dms;
						self.emit_dms_home();
					}
					"friends" => {
						self.view = View::Friends;
						self.emit_friends();
					}
					"guild" => {
						if self.guilds.iter().any(|guild| guild.id == id) {
							self.view = View::Guild(self.guilds.iter().find(|guild| guild.id == id).unwrap().id);
							self.emit_guild(&id);
						} else {
							self.emit_error("That server is not available.");
						}
					}
					"channel" => {
						let exists = self.dms.iter().any(|dm| dm.id == id)
							|| self.guilds.iter().any(|guild| guild.channels.iter().any(|channel| channel.id == id));
						if !exists {
							self.emit_error("That conversation is not available.");
							return;
						}
						self.view = View::Channel(id.clone());
						self.mark_channel_read(&id);
						self.emit_channel(&id);
					}
					_ => self.emit_error("open needs view: dms, friends, guild or channel."),
				}
			}
			"app_closed" => {
				self.view = View::Closed;
			}
			"refresh" => {
				self.emit_status();
				self.emit_current_view();
				self.emit_call();
				self.emit_unread();
			}
			"send" => self.handle_send(&value),
			"react" => self.handle_react(&value),
			"forward" => self.handle_forward(&value),
			"mark_read" => {
				if let Some(channel) = value["channel"].as_str() {
					self.mark_channel_read(channel);
					self.emit_current_view();
				}
			}
			"history" => {
				let channel = value["channel"].as_str().unwrap_or("").to_owned();
				if let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == channel) {
					let more = if !dm.older_loaded {
						dm.older_loaded = true;
						std::mem::take(&mut dm.older)
					} else {
						Vec::new()
					};
					let has_more = false;
					self.output.send_json(&json!({
						"t": "messages_more",
						"channel": channel,
						"messages": more.iter().map(DemoMessage::json).collect::<Vec<_>>(),
						"has_more": has_more,
					}));
				} else {
					self.output.send_json(&json!({
						"t": "messages_more",
						"channel": channel,
						"messages": [],
						"has_more": false,
					}));
				}
			}
			"call_start" => self.handle_call_start(value["channel"].as_str().unwrap_or("")),
			"call_answer" => self.handle_call_answer(),
			"call_decline" => self.handle_call_decline(),
			"call_hangup" | "voice_leave" => self.handle_hangup(),
			"voice_join" => self.handle_voice_join(
				value["guild"].as_str().unwrap_or(""),
				value["channel"].as_str().unwrap_or(""),
			),
			"mute" => {
				self.call.muted = value["muted"].as_bool().unwrap_or(false);
				self.emit_call();
			}
			"login_open" => {
				if self.online {
					self.emit_login("opened", "http://127.0.0.1:0/demo", "Demo mode: sign-in is simulated on your PC");
				} else {
					self.emit_login("opened", "http://127.0.0.1:0/demo", "Demo mode: sign-in is simulated on your PC");
					self.emit_login("waiting", "http://127.0.0.1:0/demo", "Scan the QR code with the Discord app on your phone");
					self.login_sequence = Some((Instant::now() + Duration::from_millis(1200), 0));
				}
			}
			"login_cancel" => {
				self.login_sequence = None;
				self.emit_login("idle", "", "");
			}
			"token_set" => {
				self.online = true;
				self.login_sequence = None;
				self.emit_login("idle", "", "");
				self.emit_status();
				self.emit_unread();
			}
			"reconnect" => {
				self.output.send_json(&json!({"t": "status", "state": "connecting", "reason": "Reconnecting…"}));
				self.reconnect_at = Some((Instant::now() + Duration::from_millis(600), true));
			}
			"sign_out" => {
				self.online = false;
				self.login_sequence = None;
				self.pending_call = None;
				self.auto_replies.clear();
				self.call = DemoCall::idle(false);
				self.emit_call();
				self.output.send_json(&json!({"t": "unread", "total": 0}));
				self.emit_login("idle", "", "");
				self.emit_status();
			}
			"image_need" => {
				let id = value["id"].as_u64().unwrap_or(0) as u32;
				if let Some((id, width, height, rgba)) = self.images.iter().find(|(img, ..)| *img == id) {
					self.output.send_image(*id, *width, *height, rgba);
				} else if let Some((id, width, height, durations, frames_rgba)) =
					self.animations.iter().find(|(img, ..)| *img == id)
				{
					self.output
						.send_animation(*id, *width, *height, durations, frames_rgba);
				} else if let Some((id, width, height, rgba)) =
					self.emoji_images.iter().find(|(img, ..)| *img == id)
				{
					self.output.send_image(*id, *width, *height, rgba);
				}
			}
			"demo_incoming" => {
				let group = value["kind"].as_str() == Some("group");
				self.incoming_call(group);
			}
			other => self.emit_error(&format!("Unknown command: {other}")),
		}
	}

	fn channel_exists(&self, channel: &str) -> bool {
		self.dms.iter().any(|dm| dm.id == channel)
			|| self
				.guilds
				.iter()
				.any(|guild| guild.channels.iter().any(|c| c.id == channel))
	}

	fn find_message(&self, channel: &str, id: u64) -> Option<DemoMessage> {
		if let Some(dm) = self.dms.iter().find(|dm| dm.id == channel) {
			return dm.messages.iter().find(|message| message.id == id).cloned();
		}
		for guild in &self.guilds {
			if let Some(found) = guild.channels.iter().find(|c| c.id == channel) {
				return found.messages.iter().find(|message| message.id == id).cloned();
			}
		}
		None
	}

	fn is_text_destination(&self, channel: &str) -> bool {
		if self.dms.iter().any(|dm| dm.id == channel) {
			return true;
		}
		self.guilds
			.iter()
			.any(|guild| guild.channels.iter().any(|c| c.id == channel && c.kind == "text"))
	}

	fn apply_demo_reaction(
		&mut self,
		channel: &str,
		message_id: u64,
		emoji_id: Option<&str>,
		name: &str,
		add: bool,
		catalog: Option<&DemoEmoji>,
	) -> Option<Value> {
		if let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == channel) {
			let message = dm.messages.iter_mut().find(|m| m.id == message_id)?;
			toggle_demo_reaction(message, emoji_id, name, add, catalog);
			return Some(message.json());
		}
		for guild in &mut self.guilds {
			if let Some(found) = guild.channels.iter_mut().find(|c| c.id == channel) {
				let message = found.messages.iter_mut().find(|m| m.id == message_id)?;
				toggle_demo_reaction(message, emoji_id, name, add, catalog);
				return Some(message.json());
			}
		}
		None
	}

	fn handle_react(&mut self, value: &Value) {
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let channel = value["channel"].as_str().unwrap_or("");
		if !self.channel_exists(channel) {
			self.emit_error("That conversation is not available.");
			return;
		}
		if !matches!(&self.view, View::Channel(id) if id == channel) {
			self.emit_error("Open the conversation before reacting.");
			return;
		}
		let Some(message_id) = parse_demo_id(&value["message"]) else {
			self.emit_error("react needs a message id.");
			return;
		};
		let Some(add) = value["add"].as_bool() else {
			self.emit_error("react needs add: true or false.");
			return;
		};
		let Some(target) = self.find_message(channel, message_id) else {
			self.emit_error("That message is not available.");
			return;
		};
		let raw_id = &value["emoji"]["id"];
		let emoji_id = match raw_id {
			Value::Null => None,
			Value::String(text) if text.trim().is_empty() => None,
			Value::String(text) => {
				let id = text.trim();
				if id.parse::<u64>().ok().filter(|id| *id != 0).is_none() {
					self.emit_error("Could not update reaction.");
					return;
				}
				Some(id.to_owned())
			}
			Value::Number(number) => match number.as_u64().filter(|id| *id != 0) {
				Some(id) => Some(id.to_string()),
				None => {
					self.emit_error("Could not update reaction.");
					return;
				}
			},
			_ => {
				self.emit_error("Could not update reaction.");
				return;
			}
		};
		let catalog = emoji_id.as_deref().and_then(demo_find_emoji);
		let name_given = value["emoji"]["name"]
			.as_str()
			.map(str::trim)
			.filter(|name| !name.is_empty())
			.map(str::to_owned);
		let name = match (&emoji_id, name_given) {
			(Some(_), Some(name)) => name,
			(Some(_), None) => match catalog {
				Some(emoji) => emoji.name.to_owned(),
				None => {
					self.emit_error("Could not update reaction.");
					return;
				}
			},
			(None, Some(name)) => name,
			(None, None) => {
				self.emit_error("react needs an emoji.");
				return;
			}
		};
		if name.chars().any(char::is_control) || name.len() > 128 {
			self.emit_error("Could not update reaction.");
			return;
		}
		let existing = target.reactions.iter().any(|reaction| match emoji_id.as_deref() {
			Some(id) => reaction.emoji_id.as_deref() == Some(id),
			None => {
				reaction.emoji_id.is_none()
					&& reaction.emoji_name.as_deref() == Some(name.as_str())
			}
		});
		if emoji_id.is_some() && catalog.is_none() && (add || !existing) {
			self.emit_error("Could not update reaction.");
			return;
		}
		match self.apply_demo_reaction(
			channel,
			message_id,
			emoji_id.as_deref(),
			&name,
			add,
			catalog,
		) {
			Some(updated) => {
				self.output.send_json(&json!({
					"t": "message",
					"channel": channel,
					"message": updated,
				}));
			}
			None => self.emit_error("That message is not available."),
		}
	}

	fn handle_forward(&mut self, value: &Value) {
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let channel = value["channel"].as_str().unwrap_or("");
		if !self.channel_exists(channel) {
			self.emit_error("That conversation is not available.");
			return;
		}
		if !matches!(&self.view, View::Channel(id) if id == channel) {
			self.emit_error("Open the conversation before forwarding.");
			return;
		}
		let Some(message_id) = parse_demo_id(&value["message"]) else {
			self.emit_error("forward needs a message id.");
			return;
		};
		if self.find_message(channel, message_id).is_none() {
			self.emit_error("Could not forward that message.");
			return;
		}
		let Some(raw_targets) = value["targets"].as_array() else {
			self.emit_error("forward needs 1 to 5 destination channels.");
			return;
		};
		let mut targets: Vec<String> = Vec::new();
		for raw in raw_targets {
			let id = match raw {
				Value::String(text) if !text.trim().is_empty() => text.trim().to_owned(),
				Value::Number(number) => number.as_u64().map(|id| id.to_string()).unwrap_or_default(),
				_ => String::new(),
			};
			if id.parse::<u64>().ok().filter(|id| *id != 0).is_none() {
				self.emit_error("forward needs 1 to 5 destination channels.");
				return;
			}
			if !targets.contains(&id) {
				targets.push(id);
			}
		}
		if targets.is_empty() || targets.len() > 5 {
			self.emit_error("forward needs 1 to 5 destination channels.");
			return;
		}
		for target in &targets {
			if !self.is_text_destination(target) {
				self.emit_error("That destination is not available.");
				return;
			}
		}
		if let Some(note) = value.get("note")
			&& let Some(text) = note.as_str()
			&& text.chars().count() > 2000
		{
			self.emit_error("Could not forward that message.");
			return;
		}
		self.output
			.send_json(&json!({"t": "toast", "text": "Forwarded", "duration_ms": 1600}));
	}

	fn handle_send(&mut self, value: &Value) {
		let channel = value["channel"].as_str().unwrap_or("").to_owned();
		let text = value["text"].as_str().unwrap_or("");
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		if !matches!(&self.view, View::Channel(id) if *id == channel) {
			self.emit_error("Open the conversation before sending.");
			return;
		}
		let trimmed = crate::viewmodel::trim_message_text(text, 2000);
		if trimmed.trim().is_empty() {
			self.emit_error("Message is empty.");
			return;
		}
		let reply_target_id = match value.get("reply_to") {
			None | Some(Value::Null) => None,
			Some(Value::String(raw)) if raw.trim().is_empty() => None,
			Some(raw) => match parse_demo_id(raw) {
				Some(id) => Some(id),
				None => {
					self.emit_error("Could not reply to that message.");
					return;
				}
			},
		};
		let reply_target = match reply_target_id {
			Some(id) => match self.find_message(&channel, id) {
				Some(target) => Some(target),
				None => {
					self.emit_error("Could not reply to that message.");
					return;
				}
			},
			None => None,
		};
		self.next_message = self.next_message.saturating_add(1);
		let id = (self.next_message << 22) | 7;
		self.next_message = self.next_message.saturating_add(1);
		let time = format_now(0);
		let (reply_author, reply_id, reply_text) = match &reply_target {
			Some(target) => (
				target.author.clone(),
				Some(target.id.to_string()),
				demo_preview_text(&target.text, crate::viewmodel::REPLY_PREVIEW_MAX_CHARS),
			),
			None => (String::new(), None, String::new()),
		};
		let own = DemoMessage {
			id,
			author: OWN_NAME.to_owned(),
			author_id: OWN_ID.to_owned(),
			image: IMG_NAZAR,
			time: time.clone(),
			text: trimmed.clone(),
			own: true,
			system: false,
			mentions: Vec::new(),
			reply: reply_author,
			reply_id,
			reply_text,
			reply_deleted: false,
			attachment: String::new(),
			media: Vec::new(),
			edited: false,
			reactions: Vec::new(),
			forwarded: false,
			forwarded_from: String::new(),
			custom_emojis: demo_custom_emojis(&trimmed),
		};
		let preview = demo_preview_text(&trimmed, 120);
		if let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == channel) {
			dm.messages.push(own.clone());
			dm.preview = format!("You: {preview}");
			dm.time = time.clone();
			let peer = user_by_name(if dm.is_group { "Sam" } else { dm.name });
			let reply_text = if dm.is_group {
				format!("{}: sounds good **{OWN_NAME}**! 🎉", peer.name)
			} else {
				format!("sounds good **{OWN_NAME}**! 🎉")
			};
			let reply_author = if dm.is_group { peer.name.to_owned() } else { dm.name.to_owned() };
			let reply_user = if dm.is_group {
				peer.clone()
			} else {
				user_by_name(dm.name)
			};
			let reply = DemoMessage {
				id: id.saturating_add(1),
				author: reply_author,
				author_id: reply_user.id.to_owned(),
				image: reply_user.image,
				time: time.clone(),
				text: reply_text,
				own: false,
				system: false,
				mentions: vec![OWN_NAME.to_owned()],
				reply: String::new(),
				reply_id: None,
				reply_text: String::new(),
				reply_deleted: false,
				attachment: String::new(),
				media: Vec::new(),
				edited: false,
				reactions: Vec::new(),
				forwarded: false,
				forwarded_from: String::new(),
				custom_emojis: Vec::new(),
			};
			self.auto_replies
				.push((Instant::now() + Duration::from_millis(1200), dm.id.to_owned(), reply));
		} else {
			for guild in &mut self.guilds {
				if let Some(ch) = guild.channels.iter_mut().find(|c| c.id == channel) {
					ch.messages.push(own.clone());
					break;
				}
			}
		}
		self.output.send_json(&json!({
			"t": "message",
			"channel": channel,
			"message": own.json(),
		}));
	}

	fn call_subtitle_for_dm(dm: &DemoDm) -> String {
		if dm.is_group {
			format!("{} people", dm.recipients.len() + 1)
		} else {
			"Voice call".into()
		}
	}

	fn start_dm_call(&mut self, dm_id: &str, ring: bool) {
		let Some(dm) = self.dms.iter().find(|dm| dm.id == dm_id) else {
			self.emit_error("Calls can only be started in a DM or group DM.");
			return;
		};
		let names: Vec<String> = dm
			.recipients
			.iter()
			.map(|recipient| {
				user_by_name(
					if *recipient == DM_ALEX {
						"Alex"
					} else if *recipient == "500000000000000003" {
						"Sam"
					} else if *recipient == "500000000000000004" {
						"Mia"
					} else if *recipient == "500000000000000005" {
						"Jo"
					} else {
						"Alex"
					},
				)
				.name
				.to_owned()
			})
			.collect();
		let kind = if dm.is_group { "group" } else { "dm" };
		let subtitle = Self::call_subtitle_for_dm(dm);
		self.call = DemoCall {
			state: if ring { "ringing_out" } else { "connecting" },
			kind,
			id: dm.id.to_owned(),
			title: dm.name.to_owned(),
			subtitle,
			guild: String::new(),
			channel: String::new(),
			participants: names,
			avatar: dm.icon,
			started_at: 0,
			muted: self.call.muted,
			privacy_code: String::new(),
		};
		self.emit_call();
		self.pending_call = Some(PendingCall {
			at: Instant::now() + Duration::from_millis(if ring { 900 } else { 200 }),
			stage: if ring { 1 } else { 2 },
		});
	}

	fn handle_call_start(&mut self, channel: &str) {
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let direct = self
			.dms
			.iter()
			.any(|dm| dm.id == channel && (dm.is_group || !dm.is_group));
		if !direct {
			self.emit_error("Calls can only be started in a DM or group DM.");
			return;
		}
		if self.call.state == "ringing_in" && self.call.id == channel {
			self.handle_call_answer();
			return;
		}
		self.start_dm_call(channel, true);
	}

	fn handle_voice_join(&mut self, guild: &str, channel: &str) {
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let Some(demo_guild) = self.guilds.iter().find(|g| g.id == guild) else {
			self.emit_error("That voice channel is not available.");
			return;
		};
		let Some(demo_channel) = demo_guild
			.channels
			.iter()
			.find(|c| c.id == channel && c.kind == "voice")
		else {
			self.emit_error("That is not a voice channel of this server.");
			return;
		};
		let mut participants: Vec<String> = demo_channel
			.members
			.iter()
			.map(|name| (*name).to_owned())
			.collect();
		participants.push(OWN_NAME.to_owned());
		self.call = DemoCall {
			state: "connecting",
			kind: "guild",
			id: channel.to_owned(),
			title: format!("#{}", demo_channel.name),
			subtitle: demo_guild.name.to_owned(),
			guild: demo_guild.name.to_owned(),
			channel: demo_channel.name.to_owned(),
			participants,
			avatar: 0,
			started_at: 0,
			muted: self.call.muted,
			privacy_code: "DEMO-1234".into(),
		};
		self.emit_call();
		self.pending_call = Some(PendingCall {
			at: Instant::now() + Duration::from_millis(500),
			stage: 2,
		});
	}

	fn handle_call_answer(&mut self) {
		if self.call.state != "ringing_in" {
			self.emit_error("No incoming call to answer.");
			return;
		}
		self.call.state = "connecting";
		self.emit_call();
		self.pending_call = Some(PendingCall {
			at: Instant::now() + Duration::from_millis(400),
			stage: 2,
		});
		self.emit_channel_for_call();
	}

	fn handle_call_decline(&mut self) {
		if self.call.state != "ringing_in" {
			self.emit_error("No incoming call to decline.");
			return;
		}
		let channel = self.call.id.clone();
		self.call = DemoCall::idle(self.call.muted);
		self.pending_call = None;
		self.emit_call();
		if matches!(&self.view, View::Channel(id) if *id == channel) {
			self.emit_channel(&channel);
		}
	}

	fn handle_hangup(&mut self) {
		let was_guild_channel = if self.call.kind == "guild" {
			Some(self.call.id.clone())
		} else {
			None
		};
		if self.call.state == "ringing_in" {
			self.call = DemoCall::idle(self.call.muted);
			self.emit_call();
		} else if self.call.state != "idle" {
			self.call = DemoCall::idle(self.call.muted);
			self.pending_call = None;
			self.emit_call();
		}
		if let Some(channel) = was_guild_channel
			&& matches!(&self.view, View::Channel(id) if *id == channel)
		{
			self.emit_channel(&channel);
		}
	}

	fn emit_channel_for_call(&self) {
		if let View::Channel(id) = &self.view
			&& id == &self.call.id
		{
			self.emit_channel(id);
		}
	}

	fn incoming_call(&mut self, group: bool) {
		if !self.online {
			self.emit_error("Not connected to Discord.");
			return;
		}
		let dm_id = if group { DM_GROUP } else { DM_ALEX };
		let Some(dm) = self.dms.iter().find(|dm| dm.id == dm_id) else {
			return;
		};
		let names: Vec<String> = if group {
			dm.recipients
				.iter()
				.map(|recipient| {
					let name = if *recipient == DM_ALEX {
						"Alex"
					} else if *recipient == "500000000000000003" {
						"Sam"
					} else if *recipient == "500000000000000004" {
						"Mia"
					} else {
						"Jo"
					};
					name.to_owned()
				})
				.collect()
		} else {
			vec![dm.name.to_owned()]
		};
		let caller = names.first().cloned().unwrap_or_else(|| dm.name.to_owned());
		self.pending_call = None;
		self.call = DemoCall {
			state: "ringing_in",
			kind: if group { "group" } else { "dm" },
			id: dm.id.to_owned(),
			title: dm.name.to_owned(),
			subtitle: Self::call_subtitle_for_dm(dm),
			guild: String::new(),
			channel: String::new(),
			participants: names.clone(),
			avatar: dm.icon,
			started_at: 0,
			muted: self.call.muted,
			privacy_code: String::new(),
		};
		self.emit_call();
		if group {
			let shown = if names.len() > 3 {
				format!("{} +{}", names[..3].join(", "), names.len() - 3)
			} else {
				names.join(", ")
			};
			self.emit_notify(
				"call_group",
				&format!("{caller} started a group call · {shown}"),
				"",
				6000,
				dm.id,
				dm.icon,
			);
		} else {
			self.emit_notify(
				"call_dm",
				&format!("{caller} is calling you"),
				"",
				6000,
				dm.id,
				dm.icon,
			);
		}
		self.emit_channel_for_call();
	}

	fn tick(&mut self) {
		let now = Instant::now();
		let elapsed = now.duration_since(self.started);
		if self.online {
			if !self.timed_dm && elapsed >= Duration::from_secs(3) {
				self.timed_dm = true;
				self.timed_dm_message();
			}
			if !self.timed_call && elapsed >= Duration::from_secs(6) {
				self.timed_call = true;
				if self.call.state == "idle" {
					self.incoming_call(false);
				}
			}
			if !self.timed_mention && elapsed >= Duration::from_secs(9) {
				self.timed_mention = true;
				self.timed_mention_message();
			}
		}
		// Pending call stage transitions.
		if let Some(pending) = &self.pending_call
			&& now >= pending.at
		{
			let stage = pending.stage;
			self.pending_call = None;
			match stage {
				1 => {
					self.call.state = "connecting";
					self.emit_call();
					self.pending_call = Some(PendingCall {
						at: now + Duration::from_millis(1000),
						stage: 2,
					});
				}
				_ => {
					self.call.state = "connected";
					self.call.started_at = std::time::SystemTime::now()
						.duration_since(std::time::UNIX_EPOCH)
						.unwrap_or_default()
						.as_millis() as u64;
					self.emit_call();
					self.pcm_next = now;
					self.emit_channel_for_call();
				}
			}
		}
		// Auto replies scheduled after `send`.
		let due: Vec<(String, DemoMessage)> = {
			let mut ready = Vec::new();
			let mut keep = Vec::new();
			for (at, channel, message) in self.auto_replies.drain(..) {
				if at <= now {
					ready.push((channel, message));
				} else {
					keep.push((at, channel, message));
				}
			}
			self.auto_replies = keep;
			ready
		};
		for (channel, message) in due {
			if let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == channel) {
				dm.messages.push(message.clone());
				dm.preview = crate::viewmodel::truncate_chars(
					&format!("{}: {}", message.author, message.text),
					120,
				);
				dm.time = message.time.clone();
				if matches!(&self.view, View::Channel(id) if *id == channel) {
					self.output.send_json(&json!({
						"t": "message",
						"channel": channel,
						"message": message.json(),
					}));
				} else {
					dm.unread = dm.unread.saturating_add(1);
					self.emit_notify(
						"dm",
						&format!("{}: {}", message.author, message.text),
						&message.text,
						4500,
						&channel,
						message.image,
					);
					self.emit_unread();
					if matches!(self.view, View::Dms) {
						self.emit_dms_home();
					}
				}
			}
		}
		// Simulated login completion.
		if let Some((at, _)) = self.login_sequence
			&& now >= at
		{
			self.login_sequence = None;
			self.online = true;
			self.emit_login("idle", "", "");
			self.emit_status();
			self.emit_unread();
		}
		// Simulated reconnect.
		if let Some((at, stage)) = self.reconnect_at
			&& now >= at
		{
			if stage {
				self.reconnect_at = Some((now + Duration::from_millis(600), false));
				self.output.send_json(&json!({"t": "status", "state": "connecting", "reason": "Reconnecting…"}));
			} else {
				self.reconnect_at = None;
				self.emit_status();
				self.emit_current_view();
				self.emit_unread();
			}
		}
		// Quiet PCM tone while a call is connected so the audio path is exercised.
		if self.call.state == "connected" && self.online {
			while now >= self.pcm_next {
				let mut frame = [0.0f32; 960];
				for sample in &mut frame {
					*sample = (self.pcm_phase.sin() as f32) * 0.03;
					self.pcm_phase += std::f64::consts::TAU * 440.0 / 48_000.0;
					if self.pcm_phase > std::f64::consts::TAU {
						self.pcm_phase -= std::f64::consts::TAU;
					}
				}
				self.output.send_pcm(&frame);
				self.pcm_next += Duration::from_millis(20);
				if now.duration_since(self.pcm_next) > Duration::from_millis(200) {
					self.pcm_next = now + Duration::from_millis(20);
				}
			}
		} else {
			self.pcm_next = now;
		}
	}

	fn timed_dm_message(&mut self) {
		let Some(dm) = self.dms.iter_mut().find(|dm| dm.id == DM_SAM) else {
			return;
		};
		self.next_message = self.next_message.saturating_add(1);
		let id = (self.next_message << 22) | 11;
		let time = format_now(0);
		let message = DemoMessage {
			id,
			author: "Sam".into(),
			author_id: "500000000000000003".into(),
			image: IMG_SAM,
			time: time.clone(),
			text: "are you coming online tonight? 🎮".into(),
			own: false,
			system: false,
			mentions: Vec::new(),
			reply: String::new(),
			reply_id: None,
			reply_text: String::new(),
			reply_deleted: false,
			attachment: String::new(),
			media: Vec::new(),
			edited: false,
			reactions: Vec::new(),
			forwarded: false,
			forwarded_from: String::new(),
			custom_emojis: Vec::new(),
		};
		let channel = dm.id.to_owned();
		if matches!(&self.view, View::Channel(id) if *id == channel) {
			// Will append below; check open before mutable borrow.
		}
		let open = matches!(&self.view, View::Channel(id) if *id == channel);
		dm.messages.push(message.clone());
		dm.preview = message.text.clone();
		dm.time = time;
		if open {
			self.output.send_json(&json!({
				"t": "message",
				"channel": channel,
				"message": message.json(),
			}));
		} else {
			dm.unread = dm.unread.saturating_add(1);
			self.emit_notify(
				"dm",
				&format!("Sam: {}", message.text),
				&message.text,
				4500,
				DM_SAM,
				IMG_SAM,
			);
			self.emit_unread();
			if matches!(self.view, View::Dms) {
				self.emit_dms_home();
			}
		}
	}

	fn timed_mention_message(&mut self) {
		let Some(guild) = self.guilds.iter_mut().find(|guild| guild.id == GUILD_NEON) else {
			return;
		};
		let Some(channel) = guild.channels.iter_mut().find(|channel| channel.id == CH_GENERAL) else {
			return;
		};
		self.next_message = self.next_message.saturating_add(1);
		let id = (self.next_message << 22) | 13;
		let message = DemoMessage {
			id,
			author: "Mia".into(),
			author_id: "500000000000000004".into(),
			image: IMG_MIA,
			time: format_now(0),
			text: format!("**{OWN_NAME}** can you join the raid at 8? @{OWN_NAME}"),
			own: false,
			system: false,
			mentions: vec![OWN_NAME.to_owned()],
			reply: String::new(),
			reply_id: None,
			reply_text: String::new(),
			reply_deleted: false,
			attachment: String::new(),
			media: Vec::new(),
			edited: false,
			reactions: Vec::new(),
			forwarded: false,
			forwarded_from: String::new(),
			custom_emojis: Vec::new(),
		};
		let channel_id = channel.id.to_owned();
		let open = matches!(&self.view, View::Channel(id) if *id == channel_id);
		channel.messages.push(message.clone());
		if open {
			self.output.send_json(&json!({
				"t": "message",
				"channel": channel_id,
				"message": message.json(),
			}));
		} else {
			channel.unread = channel.unread.saturating_add(1);
			channel.mention = true;
			self.emit_notify(
				"mention",
				&format!("Mia mentioned you in #general: {}", message.text),
				&format!("Mia mentioned you: {}", message.text),
				4500,
				CH_GENERAL,
				IMG_MIA,
			);
			self.emit_unread();
			match &self.view {
				View::Guild(id) if *id == GUILD_NEON => self.emit_guild(GUILD_NEON),
				View::Dms => self.emit_dms_home(),
				_ => {}
			}
		}
	}
}

/// Entry point for `--demo` / `VICORD_DEMO=1`.
pub fn run(output: Output, rx: Receiver<crate::app::AppMsg>) {
	Demo::new(output).run(rx);
}

#[cfg(test)]
mod tests {
	use super::*;
	use crate::protocol::{
		KIND_ANIM, KIND_IMAGE, KIND_JSON, KIND_VOICE, decode_animation_frame,
	};

	struct Harness {
		demo: Demo,
		rx: std::sync::mpsc::Receiver<(u8, Vec<u8>)>,
	}

	impl Harness {
		fn new() -> Self {
			let (out, rx) = Output::sink();
			let demo = Demo::new(out);
			demo.output.send_json(&protocol::hello_ok());
			demo.send_startup();
			Self { demo, rx }
		}

		fn drain(&self) -> Vec<Value> {
			let mut values = Vec::new();
			while let Ok((kind, payload)) = self.rx.try_recv() {
				if kind == KIND_JSON {
					values.push(serde_json::from_slice(&payload).unwrap());
				}
			}
			values
		}

		fn send(&mut self, value: Value) -> Vec<Value> {
			self.demo.handle(value);
			self.drain()
		}
	}

	#[test]
	fn startup_is_online_with_fake_account_and_images() {
		let h = Harness::new();
		let mut status = None;
		let mut images = 0;
		let mut saw_photo = false;
		let mut animations = 0;
		let mut saw_gif = false;
		while let Ok((kind, payload)) = h.rx.try_recv() {
			if kind == KIND_JSON {
				let value: Value = serde_json::from_slice(&payload).unwrap();
				if value["t"] == "hello_ok" {
					assert_eq!(value["proto"], 1);
				}
				if value["t"] == "status" {
					status = Some(value);
				}
			} else if kind == KIND_IMAGE {
				let (id, w, h, rgba) = protocol::decode_image_frame(&payload).unwrap();
				assert_ne!(id, 0);
				assert!(w > 0 && h > 0);
				assert_eq!(rgba.len(), usize::from(w) * usize::from(h) * 4);
				if id == IMG_PHOTO {
					assert_eq!((w, h), (PHOTO_W, PHOTO_H));
					saw_photo = true;
				} else {
					assert_eq!((w, h), (48, 48));
				}
				images += 1;
			} else if kind == KIND_ANIM {
				let (id, w, h, durations, frames) =
					decode_animation_frame(&payload).unwrap();
				assert_eq!((id, w, h), (IMG_GIF, GIF_W, GIF_H));
				assert_eq!(durations, vec![GIF_DELAY_MS; 4]);
				assert_eq!(frames.len(), 4 * usize::from(GIF_W) * usize::from(GIF_H) * 4);
				animations += 1;
				saw_gif = true;
			}
		}
		assert_eq!(images, 10);
		assert!(saw_photo && saw_gif);
		assert_eq!(animations, 1);
		let status = status.unwrap();
		assert_eq!(status["state"], "online");
		assert_eq!(status["account"]["display"], "Nazar");
		assert_eq!(status["account"]["avatar"], IMG_NAZAR);
	}

	#[test]
	fn views_have_expected_shape_and_content() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "open", "view": "dms"}));
		let home = events.iter().find(|e| e["t"] == "dms_home").unwrap();
		assert_eq!(home["servers"].as_array().unwrap().len(), 2);
		assert_eq!(home["items"].as_array().unwrap().len(), 5);
		assert_eq!(home["you"]["display"], "Nazar");
		let group = home["items"]
			.as_array()
			.unwrap()
			.iter()
			.find(|row| row["is_group"] == true)
			.unwrap();
		assert_eq!(group["name"], "Game Night");

		let events = h.send(json!({"t": "open", "view": "friends"}));
		let friends = events.iter().find(|e| e["t"] == "friends").unwrap();
		assert_eq!(friends["items"].as_array().unwrap().len(), 5);

		let events = h.send(json!({"t": "open", "view": "guild", "id": GUILD_NEON}));
		let guild = events.iter().find(|e| e["t"] == "guild").unwrap();
		assert_eq!(guild["name"], "Neon Riders");
		let channels = guild["channels"].as_array().unwrap();
		assert!(channels.iter().any(|c| c["type"] == "category"));
		assert!(channels.iter().any(|c| c["type"] == "text"));
		let lounge = channels.iter().find(|c| c["id"] == CH_LOUNGE).unwrap();
		assert_eq!(lounge["type"], "voice");
		assert_eq!(lounge["members"], json!(["Alex", "Sam"]));
		assert_eq!(
			lounge["member_details"],
			json!([
				{"name": "Alex", "avatar": IMG_ALEX},
				{"name": "Sam", "avatar": IMG_SAM}
			])
		);
		for server in home["servers"].as_array().unwrap() {
			assert_eq!(server["voice_active"], true);
		}

		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		assert_eq!(channel["kind"], "dm");
		assert_eq!(channel["title"], "Alex");
		assert!(channel["can_call"] == true);
		let messages = channel["messages"].as_array().unwrap();
		assert!(messages.len() >= 8);
		let all: String = messages
			.iter()
			.map(|m| m["text"].as_str().unwrap_or(""))
			.collect::<Vec<_>>()
			.join("\n");
		assert!(all.contains("**perfect**"));
		assert!(all.contains("*great*"));
		assert!(all.contains("`/join`"));
		assert!(all.contains("```"));
		assert!(all.contains('🎮'));
		assert!(messages.iter().any(|m| {
			m["attachment"] == ""
				&& m["media"]
					.as_array()
					.is_some_and(|media| media.iter().any(|item| {
						item["id"] == IMG_PHOTO && item["kind"] == "photo"
					}))
		}));
		assert!(messages.iter().any(|m| {
			m["media"]
				.as_array()
				.is_some_and(|media| media.iter().any(|item| {
					item["id"] == IMG_GIF
						&& item["kind"] == "gif"
						&& item["width"] == GIF_W
						&& item["height"] == GIF_H
				}))
		}));
		assert!(messages.iter().any(|m| m["attachment"] == "[video]"));
		assert!(messages.iter().any(|m| m["attachment"] == "[file]"));
		assert!(messages.iter().any(|m| m["reply"] == "Alex"));
		assert!(messages.iter().any(|m| m["own"] == true));
		assert!(messages.iter().any(|m| !m["mentions"].as_array().unwrap().is_empty()));
	}

	#[test]
	fn send_trims_emits_message_and_auto_reply() {
		let mut h = Harness::new();
		let _ = h.drain();
		h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let long = "x".repeat(2100);
		let events = h.send(json!({"t": "send", "channel": DM_ALEX, "text": long}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		assert_eq!(message["message"]["text"].as_str().unwrap().chars().count(), 2000);
		assert_eq!(message["message"]["own"], true);
		// Advance past the 1.2 s auto reply deadline.
		h.demo.auto_replies[0].0 = Instant::now() - Duration::from_millis(1);
		h.demo.pending_call = None;
		h.demo.tick();
		let events = h.drain();
		assert!(events.iter().any(|e| e["t"] == "message" && e["message"]["own"] == false));
	}

	#[test]
	fn timed_dm_message_raises_notify_and_unread_when_sam_dm_is_not_open() {
		let mut h = Harness::new();
		let _ = h.drain();
		h.demo.started -= Duration::from_secs(4);
		h.demo.tick();
		let events = h.drain();
		let notify = events
			.iter()
			.find(|e| e["t"] == "notify" && e["kind"] == "dm")
			.unwrap();
		assert!(notify["title"].as_str().unwrap().starts_with("Sam: "));
		assert!(notify["title"].as_str().unwrap().contains("online tonight"));
		assert!(
			notify["title"].as_str().unwrap().contains(":video_game:"),
			"toast emoji should be readable shortcodes: {}",
			notify["title"]
		);
		assert_eq!(notify["channel"], DM_SAM);
		assert_eq!(notify["avatar"], IMG_SAM);
		assert!(events.iter().any(|e| e["t"] == "unread" && e["total"].as_u64().unwrap() > 3));
	}

	#[test]
	fn incoming_dm_and_group_calls_emit_exact_toasts_and_ringing_state() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "demo_incoming"}));
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["state"], "ringing_in");
		assert_eq!(call["kind"], "dm");
		assert_eq!(call["title"], "Alex");
		assert_eq!(call["avatar"], IMG_ALEX);
		let notify = events.iter().find(|e| e["t"] == "notify").unwrap();
		assert_eq!(notify["kind"], "call_dm");
		assert_eq!(notify["title"], "Alex is calling you");
		assert_eq!(notify["channel"], DM_ALEX);
		assert_eq!(notify["avatar"], IMG_ALEX);

		let events = h.send(json!({"t": "demo_incoming", "kind": "group"}));
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["avatar"], IMG_GROUP);
		let notify = events.iter().find(|e| e["t"] == "notify").unwrap();
		assert_eq!(notify["kind"], "call_group");
		assert_eq!(notify["title"], "Alex started a group call · Alex, Sam, Jo +1");
		assert_eq!(notify["channel"], DM_GROUP);
		assert_eq!(notify["avatar"], IMG_GROUP);

		// Answer → connecting → connected, then PCM frames flow.
		let events = h.send(json!({"t": "call_answer"}));
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["state"], "connecting");
		h.demo.pending_call.as_mut().unwrap().at = Instant::now() - Duration::from_millis(1);
		h.demo.tick();
		let events = h.drain();
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["state"], "connected");
		h.demo.pcm_next = Instant::now() - Duration::from_millis(40);
		h.demo.tick();
		let mut pcm_frames = 0;
		while let Ok((kind, payload)) = h.rx.try_recv() {
			if kind == KIND_VOICE {
				assert_eq!(payload.len(), 960 * 4);
				pcm_frames += 1;
			}
		}
		assert!(pcm_frames >= 1);
	}

	#[test]
	fn call_start_and_voice_join_transition_and_never_notify_for_guild_voice() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "call_start", "channel": DM_ALEX}));
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["state"], "ringing_out");
		assert_eq!(call["kind"], "dm");
		assert_eq!(call["title"], "Alex");
		assert_eq!(call["subtitle"], "Voice call");
		assert_eq!(call["avatar"], IMG_ALEX);
		assert!(!events.iter().any(|e| e["t"] == "notify"));
		h.demo.pending_call.as_mut().unwrap().at = Instant::now() - Duration::from_millis(1);
		h.demo.tick();
		h.drain();
		h.demo.pending_call.as_mut().unwrap().at = Instant::now() - Duration::from_millis(1);
		h.demo.tick();
		let events = h.drain();
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["state"], "connected");
		assert!(call["started_at"].as_u64().unwrap() > 0);

		let events = h.send(json!({"t": "voice_join", "guild": GUILD_NEON, "channel": CH_LOUNGE}));
		assert!(!events.iter().any(|e| e["t"] == "notify"));
		let call = events.iter().find(|e| e["t"] == "call").unwrap();
		assert_eq!(call["kind"], "guild");
		assert_eq!(call["title"], "#Lounge");
		assert_eq!(call["subtitle"], "Neon Riders");
		assert_eq!(call["avatar"], 0);
		assert_eq!(call["channel"], "Lounge");
		assert_eq!(call["guild"], "Neon Riders");
		assert!(call["participants"].as_array().unwrap().contains(&json!("Alex")));
		let guild_events = h.send(json!({"t": "open", "view": "guild", "id": GUILD_NEON}));
		let guild = guild_events.iter().find(|e| e["t"] == "guild").unwrap();
		let lounge = guild["channels"]
			.as_array()
			.unwrap()
			.iter()
			.find(|c| c["id"] == CH_LOUNGE)
			.unwrap();
		assert!(lounge["members"].as_array().unwrap().contains(&json!("Nazar")));

		let events = h.send(json!({"t": "mute", "muted": true}));
		assert_eq!(events[0]["muted"], true);
		let events = h.send(json!({"t": "call_hangup"}));
		assert_eq!(events[0]["state"], "idle");
	}

	#[test]
	fn app_closed_lets_auto_replies_notify_instead_of_appending_to_hidden_chat() {
		let mut h = Harness::new();
		let _ = h.drain();
		h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		h.send(json!({"t": "send", "channel": DM_ALEX, "text": "bye"}));
		let events = h.send(json!({"t": "app_closed"}));
		assert!(!events.iter().any(|e| e["t"] == "message"));
		h.demo.auto_replies[0].0 = Instant::now() - Duration::from_millis(1);
		h.demo.tick();
		let events = h.drain();
		assert!(events.iter().any(|e| e["t"] == "notify" && e["kind"] == "dm"));
		assert!(!events.iter().any(|e| e["t"] == "message"));
		// Reopening the chat works again and shows the reply appended to the timeline.
		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		assert!(channel["messages"]
			.as_array()
			.unwrap()
			.iter()
			.any(|m| m["text"].as_str().is_some_and(|text| text.contains("sounds good"))));
	}

	#[test]
	fn demo_fixtures_cover_reactions_reply_forwarded_custom_emojis_and_channel_catalogs() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		assert_eq!(channel["emojis"], json!([]), "DMs have no server emoji catalog");
		let messages = channel["messages"].as_array().unwrap();

		// Unicode reaction fixture with count/me highlight.
		let unicode = messages
			.iter()
			.find(|m| {
				m["reactions"].as_array().is_some_and(|reactions| {
					reactions.iter().any(|r| {
						r["emoji"]["name"] == "👍"
							&& r["count"] == 2
							&& r["me"] == true
							&& r["image"] == 0
							&& r["animated"] == false
					})
				})
			})
			.expect("Unicode reaction fixture");
		assert!(unicode["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.any(|r| r["emoji"]["name"] == "🔥" && r["count"] == 1 && r["me"] == false));

		// Custom emoji reaction fixture uses the demo catalog metadata/image id.
		let custom = messages
			.iter()
			.find_map(|m| {
				m["reactions"].as_array().unwrap().iter().find(|r| {
					r["emoji"]["id"] == EMOJI_NEON_PARTY_ID
				})
			})
			.expect("custom emoji reaction fixture");
		assert_eq!(custom["emoji"]["name"], "neon_party");
		assert_eq!(custom["count"], 3);
		assert_eq!(custom["me"], false);
		assert_eq!(custom["image"], IMG_EMOJI_NEON_PARTY);
		assert_eq!(custom["animated"], true);

		// Reply fixture carries reply_id + bounded reply_text while keeping the author name.
		let reply = messages
			.iter()
			.find(|m| m["reply_id"].as_str().is_some())
			.expect("reply fixture");
		assert!(!reply["reply"].as_str().unwrap().is_empty());
		let reply_text = reply["reply_text"].as_str().unwrap();
		assert!(!reply_text.is_empty() && reply_text.chars().count() <= 80);
		assert!(reply_text.contains("/join"));
		assert_eq!(reply["reply_deleted"], false);

		// Forwarded fixture carries forwarded + best-effort origin.
		let forwarded = messages
			.iter()
			.find(|m| m["forwarded"] == true)
			.expect("forwarded fixture");
		assert_eq!(forwarded["forwarded_from"], "#announcements");
		assert!(forwarded["text"].as_str().unwrap().contains("race night"));

		// Custom emoji tag in message text is preserved for chat and projected in metadata.
		let emoji_message = messages
			.iter()
			.find(|m| {
				m["text"].as_str().is_some_and(|text| {
					text.contains(&format!("<:neon_wave:{EMOJI_NEON_WAVE_ID}>"))
						&& text.contains(&format!("<a:neon_party:{EMOJI_NEON_PARTY_ID}>"))
				})
			})
			.expect("custom emoji tag fixture");
		let custom_emojis = emoji_message["custom_emojis"].as_array().unwrap();
		assert_eq!(custom_emojis.len(), 2);
		let wave = custom_emojis
			.iter()
			.find(|e| e["id"] == EMOJI_NEON_WAVE_ID)
			.unwrap();
		assert_eq!(wave["name"], "neon_wave");
		assert_eq!(wave["animated"], false);
		assert_eq!(wave["image"], IMG_EMOJI_NEON_WAVE);
		let party = custom_emojis
			.iter()
			.find(|e| e["id"] == EMOJI_NEON_PARTY_ID)
			.unwrap();
		assert_eq!(party["name"], "neon_party");
		assert_eq!(party["animated"], true);
		assert_eq!(party["image"], IMG_EMOJI_NEON_PARTY);
		assert_eq!(emoji_message["text"].as_str().unwrap(), format!(
			"server emoji test <:neon_wave:{EMOJI_NEON_WAVE_ID}> and <a:neon_party:{EMOJI_NEON_PARTY_ID}>"
		));

		// Guild text/voice channel snapshots expose that server's emoji catalog.
		let events = h.send(json!({"t": "open", "view": "channel", "id": CH_GENERAL}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		let emojis = channel["emojis"].as_array().unwrap();
		assert_eq!(emojis.len(), 2);
		assert!(emojis.iter().any(|e| e["id"] == EMOJI_NEON_PARTY_ID
			&& e["name"] == "neon_party"
			&& e["animated"] == true
			&& e["image"] == IMG_EMOJI_NEON_PARTY));
		assert!(emojis.iter().any(|e| e["id"] == EMOJI_NEON_WAVE_ID
			&& e["name"] == "neon_wave"
			&& e["animated"] == false
			&& e["image"] == IMG_EMOJI_NEON_WAVE));

		let events = h.send(json!({"t": "open", "view": "channel", "id": CH_WELCOME}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		let emojis = channel["emojis"].as_array().unwrap();
		assert_eq!(emojis.len(), 1);
		assert_eq!(emojis[0]["id"], EMOJI_OWLS_HOOT_ID);
		assert_eq!(emojis[0]["image"], IMG_EMOJI_OWLS_HOOT);

		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_GROUP}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		assert_eq!(channel["emojis"], json!([]));
	}

	#[test]
	fn demo_react_toggles_unicode_and_custom_reactions_and_rejects_invalid() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		let message_id = channel["messages"]
			.as_array()
			.unwrap()
			.iter()
			.find(|m| {
				m["reactions"].as_array().is_some_and(|reactions| {
					reactions.iter().any(|r| r["emoji"]["name"] == "👍")
				})
			})
			.unwrap()["id"]
			.as_str()
			.unwrap()
			.to_owned();

		// Remove the player's 👍 reaction: me flips false and count drops by one.
		let events = h.send(json!({
			"t": "react",
			"channel": DM_ALEX,
			"message": message_id,
			"emoji": {"name": "👍"},
			"add": false
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		let thumbs = message["message"]["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.find(|r| r["emoji"]["name"] == "👍")
			.unwrap();
		assert_eq!(thumbs["me"], false);
		assert_eq!(thumbs["count"], 1);

		// Add it back: me true and count restored.
		let events = h.send(json!({
			"t": "react",
			"channel": DM_ALEX,
			"message": message_id,
			"emoji": {"name": "👍"},
			"add": true
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		let thumbs = message["message"]["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.find(|r| r["emoji"]["name"] == "👍")
			.unwrap();
		assert_eq!(thumbs["me"], true);
		assert_eq!(thumbs["count"], 2);

		// Add a new Unicode reaction.
		let events = h.send(json!({
			"t": "react",
			"channel": DM_ALEX,
			"message": message_id,
			"emoji": {"name": "😂"},
			"add": true
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		let laugh = message["message"]["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.find(|r| r["emoji"]["name"] == "😂")
			.unwrap();
		assert_eq!(laugh["count"], 1);
		assert_eq!(laugh["me"], true);
		assert_eq!(laugh["image"], 0);
		assert_eq!(laugh["animated"], false);

		// Add a custom emoji reaction by id (name/catalog metadata resolved by demo).
		let events = h.send(json!({
			"t": "react",
			"channel": DM_ALEX,
			"message": message_id,
			"emoji": {"id": EMOJI_NEON_PARTY_ID},
			"add": true
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		let custom = message["message"]["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.find(|r| r["emoji"]["id"] == EMOJI_NEON_PARTY_ID)
			.unwrap();
		assert_eq!(custom["emoji"]["name"], "neon_party");
		assert_eq!(custom["count"], 1);
		assert_eq!(custom["me"], true);
		assert_eq!(custom["image"], IMG_EMOJI_NEON_PARTY);
		assert_eq!(custom["animated"], true);

		// Remove the custom reaction again: it disappears when the count reaches zero.
		let events = h.send(json!({
			"t": "react",
			"channel": DM_ALEX,
			"message": message_id,
			"emoji": {"id": EMOJI_NEON_PARTY_ID},
			"add": false
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap();
		assert!(!message["message"]["reactions"]
			.as_array()
			.unwrap()
			.iter()
			.any(|r| r["emoji"]["id"] == EMOJI_NEON_PARTY_ID));

		// Unknown custom emoji id / unknown message / missing add emit errors.
		for value in [
			json!({"t": "react", "channel": DM_ALEX, "message": message_id,
				"emoji": {"id": "999999999"}, "add": true}),
			json!({"t": "react", "channel": DM_ALEX, "message": "999999999",
				"emoji": {"name": "👍"}, "add": true}),
			json!({"t": "react", "channel": DM_ALEX, "message": message_id,
				"emoji": {"name": "👍"}}),
			json!({"t": "react", "channel": DM_ALEX, "message": message_id,
				"emoji": {}, "add": true}),
		] {
			let events = h.send(value);
			assert!(events.iter().any(|e| e["t"] == "error"), "{events:?}");
		}
	}

	#[test]
	fn demo_send_reply_sets_reply_fields_and_preserves_custom_emoji_tags() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		let target = channel["messages"]
			.as_array()
			.unwrap()
			.iter()
			.find(|m| {
				m["text"]
					.as_str()
					.is_some_and(|text| text.contains("try `/join`"))
			})
			.unwrap();
		let target_id = target["id"].as_str().unwrap().to_owned();
		let target_author = target["author"].as_str().unwrap().to_owned();

		let events = h.send(json!({
			"t": "send",
			"channel": DM_ALEX,
			"text": "my reply",
			"reply_to": target_id
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap()["message"].clone();
		assert_eq!(message["text"], "my reply");
		assert_eq!(message["reply"], target_author);
		assert_eq!(message["reply_id"], target_id);
		let reply_text = message["reply_text"].as_str().unwrap();
		assert!(!reply_text.is_empty() && reply_text.chars().count() <= 80);
		assert!(reply_text.contains("/join"));
		assert_eq!(message["reply_deleted"], false);

		// Custom emoji tags stay raw in message text and carry lazy metadata.
		let text = format!("look <:neon_wave:{EMOJI_NEON_WAVE_ID}>");
		let events = h.send(json!({
			"t": "send",
			"channel": DM_ALEX,
			"text": text
		}));
		let message = events.iter().find(|e| e["t"] == "message").unwrap()["message"].clone();
		assert_eq!(message["text"], text);
		let custom_emojis = message["custom_emojis"].as_array().unwrap();
		assert_eq!(custom_emojis.len(), 1);
		assert_eq!(custom_emojis[0]["id"], EMOJI_NEON_WAVE_ID);
		assert_eq!(custom_emojis[0]["name"], "neon_wave");
		assert_eq!(custom_emojis[0]["animated"], false);
		assert_eq!(custom_emojis[0]["image"], IMG_EMOJI_NEON_WAVE);
		// DM row preview still strips custom emoji tags to readable :name:.
		let dm = h.demo.dms.iter().find(|dm| dm.id == DM_ALEX).unwrap();
		assert!(dm.preview.contains("look :neon_wave:"));
		assert!(!dm.preview.contains("<:neon_wave:"));

		// Unknown reply target is rejected with an error.
		let events = h.send(json!({
			"t": "send",
			"channel": DM_ALEX,
			"text": "nope",
			"reply_to": "999999999"
		}));
		assert!(events.iter().any(|e| e["t"] == "error"));
	}

	#[test]
	fn demo_forward_validates_and_emits_forwarded_toast() {
		let mut h = Harness::new();
		let _ = h.drain();
		let events = h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let channel = events.iter().find(|e| e["t"] == "channel").unwrap();
		let message_id = channel["messages"][0]["id"].as_str().unwrap().to_owned();

		for target in [DM_GROUP, CH_GENERAL] {
			let events = h.send(json!({
				"t": "forward",
				"channel": DM_ALEX,
				"message": message_id,
				"targets": [target]
			}));
			let toast = events
				.iter()
				.find(|e| e["t"] == "toast")
				.expect("forward ack toast");
			assert_eq!(toast["text"], "Forwarded");
			assert_eq!(toast["duration_ms"], 1600);
			assert!(!events.iter().any(|e| e["t"] == "error"), "{events:?}");
		}

		// Invalid source selection, message, targets, or destination emit errors, no toast.
		for value in [
			json!({"t": "forward", "channel": CH_GENERAL, "message": message_id,
				"targets": [DM_GROUP]}),
			json!({"t": "forward", "channel": DM_ALEX, "message": "999999999",
				"targets": [DM_GROUP]}),
			json!({"t": "forward", "channel": DM_ALEX, "message": message_id,
				"targets": []}),
			json!({"t": "forward", "channel": DM_ALEX, "message": message_id,
				"targets": ["999999999"]}),
			json!({"t": "forward", "channel": DM_ALEX, "message": message_id,
				"targets": [DM_ALEX, DM_GROUP, DM_SAM, DM_MIA, DM_WORK, CH_GENERAL]}),
		] {
			let events = h.send(value);
			assert!(events.iter().any(|e| e["t"] == "error"), "{events:?}");
			assert!(!events.iter().any(|e| e["t"] == "toast"));
		}
	}

	#[test]
	fn demo_image_need_serves_lazy_custom_emoji_frames() {
		let mut h = Harness::new();
		let _ = h.drain();
		for (image_id, width, expected_height) in [
			(IMG_EMOJI_NEON_PARTY, 48, 48),
			(IMG_EMOJI_NEON_WAVE, 48, 48),
			(IMG_EMOJI_OWLS_HOOT, 48, 48),
		] {
			h.demo.handle(json!({"t": "image_need", "id": image_id}));
			let (kind, payload) = h.rx.try_recv().unwrap();
			assert_eq!(kind, KIND_IMAGE);
			let (id, w, height, rgba) = protocol::decode_image_frame(&payload).unwrap();
			assert_eq!((id, w, height), (image_id, width, expected_height));
			assert_eq!(rgba.len(), usize::from(width) * usize::from(height) * 4);
			// Rounded transparent corners plus an opaque centre pixel.
			assert_eq!(rgba[3], 0);
			let centre = (usize::from(height) / 2 * usize::from(width) + usize::from(width) / 2) * 4;
			assert_eq!(rgba[centre + 3], 255);
		}
	}

	#[test]
	fn history_mark_read_image_need_ping_and_sign_out_work() {
		let mut h = Harness::new();
		let _ = h.drain();
		h.send(json!({"t": "open", "view": "channel", "id": DM_ALEX}));
		let events = h.send(json!({"t": "history", "channel": DM_ALEX}));
		let more = events.iter().find(|e| e["t"] == "messages_more").unwrap();
		assert_eq!(more["messages"].as_array().unwrap().len(), 5);
		assert_eq!(more["has_more"], false);

		h.send(json!({"t": "open", "view": "dms"}));
		let before = h.demo.total_unread();
		assert!(before > 0);
		let events = h.send(json!({"t": "mark_read", "channel": DM_GROUP}));
		assert!(events.iter().any(|e| e["t"] == "unread"));
		assert!(h.demo.total_unread() < before);

		h.demo.handle(json!({"t": "image_need", "id": IMG_ALEX}));
		let (kind, payload) = h.rx.try_recv().unwrap();
		assert_eq!(kind, KIND_IMAGE);
		assert_eq!(protocol::decode_image_frame(&payload).unwrap().0, IMG_ALEX);

		h.demo.handle(json!({"t": "image_need", "id": IMG_PHOTO}));
		let (kind, payload) = h.rx.try_recv().unwrap();
		assert_eq!(kind, KIND_IMAGE);
		let (id, w, height, rgba) = protocol::decode_image_frame(&payload).unwrap();
		assert_eq!((id, w, height), (IMG_PHOTO, PHOTO_W, PHOTO_H));
		assert_eq!(rgba.len(), usize::from(PHOTO_W) * usize::from(PHOTO_H) * 4);

		h.demo.handle(json!({"t": "image_need", "id": IMG_GIF}));
		let (kind, payload) = h.rx.try_recv().unwrap();
		assert_eq!(kind, KIND_ANIM);
		let (id, w, height, durations, frames) = decode_animation_frame(&payload).unwrap();
		assert_eq!((id, w, height), (IMG_GIF, GIF_W, GIF_H));
		assert_eq!(durations.len(), 4);
		assert_eq!(frames.len(), 4 * usize::from(GIF_W) * usize::from(GIF_H) * 4);

		let events = h.send(json!({"t": "ping"}));
		assert_eq!(events[0]["t"], "pong");

		let events = h.send(json!({"t": "sign_out"}));
		assert!(events
			.iter()
			.any(|e| e["t"] == "status" && e["state"] == "signed_out"));
		let events = h.send(json!({"t": "login_open"}));
		assert!(events
			.iter()
			.any(|e| e["t"] == "login" && e["state"] == "opened"));
		let events = h.send(json!({"t": "token_set", "token": "demo"}));
		assert!(events
			.iter()
			.any(|e| e["t"] == "status" && e["state"] == "online"));
	}
}
