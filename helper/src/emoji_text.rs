//! Unicode emoji -> readable `:shortcode:` text for game notification toasts.
//!
//! The title's native notification font has no colour emoji glyphs, so the helper turns emoji
//! in notification titles/previews into names from the bundled Twemoji table (`names.tsv`,
//! generated next to `assets/emoji/index.tsv`). Chat messages keep the raw Unicode emoji for
//! the mod's Twemoji renderer.
use std::collections::HashMap;
use std::sync::OnceLock;

const NAMES_TSV: &str = include_str!("../../assets/emoji/names.tsv");

fn names() -> &'static HashMap<&'static str, &'static str> {
	static NAMES: OnceLock<HashMap<&'static str, &'static str>> = OnceLock::new();
	NAMES.get_or_init(|| {
		let mut map = HashMap::new();
		for line in NAMES_TSV.lines() {
			let line = line.strip_suffix('\r').unwrap_or(line);
			if let Some((key, name)) = line.split_once('\t')
				&& !key.is_empty()
				&& !name.is_empty()
			{
				map.insert(key, name);
			}
		}
		map
	})
}

fn is_modifier(cp: u32) -> bool {
	cp == 0xFE0F
		|| cp == 0x20E3
		|| (0x1F3FB..=0x1F3FF).contains(&cp)
		|| (0xE0020..=0xE007F).contains(&cp)
}

fn is_regional(cp: u32) -> bool {
	(0x1F1E6..=0x1F1FF).contains(&cp)
}

fn hex_key(cps: &[char]) -> String {
	let mut key = String::new();
	for ch in cps {
		let cp = *ch as u32;
		if cp == 0xFE0F {
			continue;
		}
		if !key.is_empty() {
			key.push('-');
		}
		use std::fmt::Write as _;
		let _ = write!(key, "{cp:x}");
	}
	key
}

/// Replace every recognised Unicode emoji cluster with `:<name>:` using the bundled table.
/// Unknown emoji/text is left untouched so nothing is lost.
pub fn to_shortcodes(text: &str) -> String {
	if !text.chars().any(|ch| ch as u32 >= 0x00A9) {
		return text.to_owned();
	}
	let table = names();
	let chars: Vec<char> = text.chars().collect();
	let mut out = String::with_capacity(text.len() + 8);
	let mut i = 0;
	while i < chars.len() {
		let cp = chars[i] as u32;
		let mut end = i + 1;
		if is_regional(cp) && i + 1 < chars.len() && is_regional(chars[i + 1] as u32) {
			end = i + 2;
		} else {
			loop {
				while end < chars.len() && is_modifier(chars[end] as u32) {
					end += 1;
				}
				if end + 1 < chars.len() && chars[end] as u32 == 0x200D {
					end += 2;
					continue;
				}
				break;
			}
		}
		let key = hex_key(&chars[i..end]);
		if let Some(name) = table.get(key.as_str()) {
			out.push(':');
			out.push_str(name);
			out.push(':');
			i = end;
			continue;
		}
		// Fallback: consume the whole cluster but map only its base codepoint (e.g. an unknown
		// ZWJ combination still shows its base emoji name instead of tofu).
		if end > i + 1
			&& let Some(name) = table.get(hex_key(&chars[i..i + 1]).as_str())
		{
			out.push(':');
			out.push_str(name);
			out.push(':');
			i = end;
			continue;
		}
		for ch in &chars[i..end] {
			out.push(*ch);
		}
		i = end;
	}
	out
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn bundled_names_load_and_cover_common_emoji() {
		let table = names();
		assert!(table.len() > 3000, "names table too small: {}", table.len());
		assert_eq!(table.get("1f602"), Some(&"joy"));
		assert_eq!(table.get("1f525"), Some(&"fire"));
		assert_eq!(table.get("1f44d"), Some(&"thumbsup"));
		assert_eq!(table.get("1f44e"), Some(&"thumbsdown"));
	}

	#[test]
	fn converts_emoji_clusters_to_shortcodes_and_keeps_text() {
		assert_eq!(to_shortcodes("plain text, no emoji!"), "plain text, no emoji!");
		assert_eq!(to_shortcodes("lol 😂"), "lol :joy:");
		assert_eq!(to_shortcodes("🔥🔥"), ":fire::fire:");
		assert_eq!(to_shortcodes("thumbs 👍🏻"), "thumbs :thumbs_up_light_skin_tone:");
		assert_eq!(to_shortcodes("thumbs 👍🏽"), "thumbs :thumbs_up_medium_skin_tone:");
		assert_eq!(to_shortcodes("USA 🇺🇸"), "USA :us:");
		assert_eq!(to_shortcodes("key 1️⃣"), "key :one:");
		assert_eq!(
			to_shortcodes("coder 👩‍💻"),
			"coder :female_technologist:"
		);
		assert_eq!(to_shortcodes("in #general 🎮"), "in #general :video_game:");
		// Unknown symbols stay as typed.
		assert_eq!(to_shortcodes("a § b"), "a § b");
	}
}
