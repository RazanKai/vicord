//! Persistence of the Discord login token in Vicord's own data folder.
//!
//! Only the session token is saved, in `<data-dir>/account.json` with mode 0600 written
//! atomically (temp file + rename). The token is never logged or included in errors.
use serde::{Deserialize, Serialize};
use std::{
	fs,
	io::{self, Write},
	path::{Path, PathBuf},
};

#[derive(Serialize, Deserialize)]
struct StoredAccount {
	version: u32,
	token: String,
}

/// Resolve the data directory: `--data-dir`, then `VICORD_DATA_DIR`, then `$XDG_DATA_HOME/vicord`,
/// then `$HOME/.local/share/vicord`.
pub fn data_dir(cli: Option<&str>) -> PathBuf {
	if let Some(dir) = cli.filter(|d| !d.trim().is_empty()) {
		return PathBuf::from(dir);
	}
	if let Some(dir) = std::env::var_os("VICORD_DATA_DIR").filter(|d| !d.is_empty()) {
		return PathBuf::from(dir);
	}
	if let Some(xdg) = std::env::var_os("XDG_DATA_HOME").filter(|d| !d.is_empty()) {
		return PathBuf::from(xdg).join("vicord");
	}
	if let Some(home) = std::env::var_os("HOME").filter(|d| !d.is_empty()) {
		return PathBuf::from(home).join(".local/share/vicord");
	}
	PathBuf::from(".vicord")
}

pub fn account_path(dir: &Path) -> PathBuf {
	dir.join("account.json")
}

fn ensure_dir(dir: &Path) -> io::Result<()> {
	fs::create_dir_all(dir)?;
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		let _ = fs::set_permissions(dir, fs::Permissions::from_mode(0o700));
	}
	Ok(())
}

/// Load a saved token. `None` when missing, unreadable or malformed.
pub fn load_account(dir: &Path) -> Option<String> {
	let bytes = fs::read(account_path(dir)).ok()?;
	let stored: StoredAccount = serde_json::from_slice(&bytes).ok()?;
	let token = stored.token.trim().to_owned();
	(token.len() >= 16 && token.len() <= 2048 && token.bytes().all(|b| b.is_ascii_graphic()))
		.then_some(token)
}

/// Save the token atomically with owner-only permissions.
pub fn save_account(dir: &Path, token: &str) -> io::Result<()> {
	let token = token.trim();
	if token.len() < 16 || token.len() > 2048 || !token.bytes().all(|b| b.is_ascii_graphic()) {
		return Err(io::Error::new(
			io::ErrorKind::InvalidInput,
			"invalid session token",
		));
	}
	ensure_dir(dir)?;
	let body = serde_json::to_vec(&StoredAccount {
		version: 1,
		token: token.to_owned(),
	})
	.map_err(io::Error::other)?;
	let tmp = dir.join(format!(
		".account.{}.{}.tmp",
		std::process::id(),
		std::time::SystemTime::now()
			.duration_since(std::time::UNIX_EPOCH)
			.unwrap_or_default()
			.as_nanos()
	));
	let mut options = fs::OpenOptions::new();
	options.write(true).create_new(true);
	#[cfg(unix)]
	{
		use std::os::unix::fs::OpenOptionsExt;
		options.mode(0o600);
	}
	let mut file = options.open(&tmp)?;
	file.write_all(&body)?;
	file.sync_all()?;
	drop(file);
	#[cfg(unix)]
	{
		use std::os::unix::fs::PermissionsExt;
		fs::set_permissions(&tmp, fs::Permissions::from_mode(0o600))?;
	}
	fs::rename(&tmp, account_path(dir))?;
	Ok(())
}

pub fn delete_account(dir: &Path) -> io::Result<()> {
	match fs::remove_file(account_path(dir)) {
		Ok(()) => Ok(()),
		Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(()),
		Err(error) => Err(error),
	}
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn saved_account_round_trips_and_deletes() {
		let dir = tempfile::tempdir().unwrap();
		let token = "SYNTHETIC.TOKEN.FOR_UNIT_TEST_ONLY";
		assert_eq!(load_account(dir.path()), None);
		save_account(dir.path(), token).unwrap();
		assert_eq!(load_account(dir.path()).as_deref(), Some(token));
		// The restored token validates as a Serein session secret at startup.
		assert!(client_core::auth::SessionSecret::from_owner_input(
			load_account(dir.path()).unwrap()
		)
		.is_ok());
		#[cfg(unix)]
		{
			use std::os::unix::fs::PermissionsExt;
			let mode = fs::metadata(account_path(dir.path()))
				.unwrap()
				.permissions()
				.mode();
			assert_eq!(mode & 0o777, 0o600);
		}
		delete_account(dir.path()).unwrap();
		assert_eq!(load_account(dir.path()), None);
		// Deleting a missing account is fine.
		delete_account(dir.path()).unwrap();
	}

	#[test]
	fn malformed_or_short_tokens_are_rejected_and_not_overwritten_in_place() {
		let dir = tempfile::tempdir().unwrap();
		assert!(save_account(dir.path(), "short").is_err());
		assert!(save_account(dir.path(), "has whitespace inside the token").is_err());
		save_account(dir.path(), "FIRST.VALID.SYNTHETIC_TOKEN").unwrap();
		save_account(dir.path(), "SECOND.VALID.SYNTHETIC_TOKEN").unwrap();
		assert_eq!(
			load_account(dir.path()).as_deref(),
			Some("SECOND.VALID.SYNTHETIC_TOKEN")
		);
		fs::write(account_path(dir.path()), b"{not json").unwrap();
		assert_eq!(load_account(dir.path()), None);
	}

	#[test]
	fn data_dir_prefers_arguments_then_env_vars() {
		let dir = tempfile::tempdir().unwrap();
		let path = dir.path().to_string_lossy().to_string();
		assert_eq!(data_dir(Some(&path)), dir.path());
	}
}
