//! PC sign-in: local login page, QR (remote-auth) loop, email/password + 2FA, and token entry.
//!
//! Reuses Serein's `discord_api::login::LoginApi` and `discord_gateway::remote_auth::RemoteAuth`.
//! Secrets are validated against REST `/users/@me` (bots rejected) before the controller tries a
//! Gateway connection; only after READY does the controller save the token.
use crate::{
	app::AppMsg,
	login_page::{LoginPage, PageRequest, PageState},
};
use client_core::auth::SessionSecret;
use discord_api::login::{Exchange, LoginApi, LoginError, MfaChallenge, MfaMethod, Step};
use discord_gateway::remote_auth::{Progress as QrProgress, RemoteAuth, Stop};
use serde_json::Value;
use std::{sync::Arc, time::Duration};
use tokio::{sync::mpsc, task::JoinHandle};

pub const LOGIN_MESSAGE_CAPTCHA: &str =
	"Discord asked for a CAPTCHA or passkey. Scan the QR code with your phone or paste a token below.";
pub const LOGIN_MESSAGE_QR: &str = "Scan the QR code with the Discord app on your phone";
pub const LOGIN_MESSAGE_MFA: &str = "Enter your two-factor authentication code";

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LoginReport {
	pub state: &'static str,
	pub url: String,
	pub message: String,
}

pub enum LoginCmd {
	Open,
	Cancel,
	Token { token: String },
	CandidateResult { ok: bool, message: String },
	Shutdown,
}

#[derive(Clone)]
pub struct LoginManager {
	tx: mpsc::UnboundedSender<LoginCmd>,
}

impl LoginManager {
	pub fn open(&self) {
		let _ = self.tx.send(LoginCmd::Open);
	}
	pub fn cancel(&self) {
		let _ = self.tx.send(LoginCmd::Cancel);
	}
	pub fn token(&self, token: String) {
		let _ = self.tx.send(LoginCmd::Token { token });
	}
	pub fn candidate_result(&self, ok: bool, message: impl Into<String>) {
		let _ = self.tx.send(LoginCmd::CandidateResult {
			ok,
			message: message.into(),
		});
	}
	pub fn shutdown(&self) {
		let _ = self.tx.send(LoginCmd::Shutdown);
	}
}

enum QrEvent {
	Code(String),
	Scanned(Option<String>),
	Token(SessionSecret),
	Captcha,
	Stopped {
		expired: bool,
		message: String,
	},
}

/// Validate a user token against REST `/users/@me`, rejecting bot accounts.
pub async fn validate_user_token(secret: &SessionSecret) -> Result<(), String> {
	use wreq::header::{AUTHORIZATION, HeaderValue, USER_AGENT};
	let client = client_core::fingerprint::client_builder()
		.build()
		.map_err(|_| "Could not start a network client.".to_owned())?;
	let url = format!("{}/users/@me", discord_api::api_base());
	let mut request = client.get(&url).header(USER_AGENT, client_core::fingerprint::user_agent());
	if let Ok(mut value) = HeaderValue::from_str(secret.expose()) {
		value.set_sensitive(true);
		request = request.header(AUTHORIZATION, value);
	} else {
		return Err("That token contains invalid characters.".into());
	}
	if let Ok(value) = HeaderValue::from_str(&client_core::fingerprint::super_properties()) {
		request = request.header("x-super-properties", value);
	}
	let request = client_core::fingerprint::discord_request(request, &url);
	let response = tokio::time::timeout(Duration::from_secs(20), request.send())
		.await
		.map_err(|_| "Could not reach Discord. Check your connection and try again.".to_owned())?
		.map_err(|_| "Could not reach Discord. Check your connection and try again.".to_owned())?;
	let status = response.status();
	if status.as_u16() == 401 || status.as_u16() == 403 {
		return Err("Discord rejected that token. Check it and try again.".into());
	}
	if status.as_u16() == 429 {
		return Err("Discord is rate limiting sign-in. Wait a moment and try again.".into());
	}
	if !status.is_success() {
		return Err(format!("Discord answered with HTTP {}.", status.as_u16()));
	}
	let bytes = response
		.bytes()
		.await
		.map_err(|_| "Discord sent a response Vicord could not read.".to_owned())?;
	let user: Value = serde_json::from_slice(&bytes)
		.map_err(|_| "Discord sent a response Vicord could not read.".to_owned())?;
	if user["bot"].as_bool() == Some(true) {
		return Err("Bot accounts are not supported. Sign in with a personal Discord account.".into());
	}
	if user["id"].as_str().is_none_or(str::is_empty) {
		return Err("Discord did not return an account for that token.".into());
	}
	Ok(())
}

pub(crate) fn open_browser(url: &str) {
	let url = url.to_owned();
	std::thread::spawn(move || {
		let _ = std::process::Command::new("xdg-open")
			.arg(&url)
			.stdin(std::process::Stdio::null())
			.stdout(std::process::Stdio::null())
			.stderr(std::process::Stdio::null())
			.spawn();
	});
}

struct Flow {
	active: bool,
	page: Option<LoginPage>,
	requests: Option<mpsc::UnboundedReceiver<PageRequest>>,
	api: Option<Arc<LoginApi>>,
	qr_task: Option<JoinHandle<()>>,
	qr_url: String,
	page_url: String,
	mfa: Option<MfaChallenge>,
	awaiting: bool,
	done: bool,
	auto_open: bool,
}

impl Flow {
	fn emit(&self, to_controller: &std::sync::mpsc::Sender<AppMsg>, state: &'static str, message: &str) {
		let _ = to_controller.send(AppMsg::Login(LoginReport {
			state,
			url: self.page.as_ref().map(|_| self.page_url.clone()).unwrap_or_default(),
			message: message.to_owned(),
		}));
	}

	fn set_page(&self, change: impl FnOnce(&mut PageState)) {
		if let Some(page) = &self.page {
			page.update(change);
		}
	}

	fn ensure_page(&mut self) -> Result<(), String> {
		if self.page.is_some() {
			return Ok(());
		}
		let (requests, rx) = mpsc::unbounded_channel();
		let page = LoginPage::start(requests).map_err(|_| {
			"Could not open the local sign-in page on 127.0.0.1.".to_owned()
		})?;
		self.page_url = page.url();
		self.page = Some(page);
		self.requests = Some(rx);
		Ok(())
	}

	fn ensure_api(&mut self) -> Result<Arc<LoginApi>, String> {
		if let Some(api) = &self.api {
			return Ok(api.clone());
		}
		let api = Arc::new(LoginApi::new().map_err(|_| {
			"Could not start the sign-in client. Try again in a moment.".to_owned()
		})?);
		self.api = Some(api.clone());
		let warm = api.clone();
		tokio::spawn(async move { warm.open_page().await });
		Ok(api)
	}

	fn stop_qr(&mut self) {
		if let Some(task) = self.qr_task.take() {
			task.abort();
		}
	}

	fn start_qr(&mut self, api: Arc<LoginApi>, qr_tx: mpsc::UnboundedSender<QrEvent>) {
		self.stop_qr();
		self.qr_url.clear();
		self.set_page(|page| {
			page.status = "Connecting to Discord…".into();
			page.qr_svg.clear();
			page.qr_url.clear();
			page.error.clear();
		});
		self.qr_task = Some(tokio::spawn(async move {
			let auth = match tokio::task::spawn_blocking(RemoteAuth::new).await {
				Ok(Ok(auth)) => auth,
				_ => {
					let _ = qr_tx.send(QrEvent::Stopped {
						expired: false,
						message: "Could not create a QR sign-in key.".into(),
					});
					return;
				}
			};
			let progress_tx = qr_tx.clone();
			let ticket = auth
				.approve(move |progress| match progress {
					QrProgress::Code(url) => {
						let _ = progress_tx.send(QrEvent::Code(url));
					}
					QrProgress::Scanned(account) => {
						let _ = progress_tx.send(QrEvent::Scanned(account.map(|a| a.name)));
					}
				})
				.await;
			let ticket = match ticket {
				Ok(ticket) => ticket,
				Err(Stop::Expired) => {
					let _ = qr_tx.send(QrEvent::Stopped {
						expired: true,
						message: String::new(),
					});
					return;
				}
				Err(Stop::Cancelled) => {
					let _ = qr_tx.send(QrEvent::Stopped {
						expired: false,
						message: "The sign-in was cancelled on the phone.".into(),
					});
					return;
				}
				Err(Stop::Failed(message)) => {
					let _ = qr_tx.send(QrEvent::Stopped {
						expired: false,
						message: message.to_owned(),
					});
					return;
				}
			};
			match api.remote_auth(&ticket, None).await {
				Ok(Exchange::Encrypted(encrypted)) => match auth.open_token(&encrypted) {
					Some(secret) => {
						let _ = qr_tx.send(QrEvent::Token(secret));
					}
					None => {
						let _ = qr_tx.send(QrEvent::Stopped {
							expired: false,
							message: "Discord's QR sign-in answer could not be opened.".into(),
						});
					}
				},
				Ok(Exchange::Captcha(_)) => {
					let _ = qr_tx.send(QrEvent::Captcha);
				}
				Err(error) => {
					let _ = qr_tx.send(QrEvent::Stopped {
						expired: false,
						message: error.to_string(),
					});
				}
			}
		}));
	}

	/// Apply the controller's verdict for a login candidate. Success stops the local page
	/// server immediately; failure keeps the page open with the error shown.
	fn candidate_result(
		&mut self,
		ok: bool,
		message: &str,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
	) -> bool {
		self.awaiting = false;
		if ok {
			self.done = false;
			self.active = false;
			self.stop_qr();
			self.page = None;
			self.requests = None;
			self.page_url.clear();
			self.qr_url.clear();
			self.mfa = None;
			self.emit(to_controller, "idle", "");
			true
		} else {
			self.set_page(|page| {
				page.busy = false;
				page.error = message.to_owned();
				page.status = "Sign-in was not completed.".into();
			});
			self.emit(to_controller, "error", message);
			false
		}
	}

	fn stop_session(&mut self, to_controller: &std::sync::mpsc::Sender<AppMsg>) {
		self.stop_qr();
		self.active = false;
		self.mfa = None;
		self.awaiting = false;
		self.done = false;
		self.page = None;
		self.requests = None;
		self.emit(to_controller, "idle", "");
	}

	fn submit_candidate(
		&mut self,
		secret: SessionSecret,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
	) {
		self.awaiting = true;
		self.set_page(|page| {
			page.busy = true;
			page.error.clear();
			page.status = "Checking your login…".into();
		});
		self.emit(to_controller, "waiting", "Checking your login…");
		let _ = to_controller.send(AppMsg::TokenCandidate { secret: Arc::new(secret) });
	}

	async fn submit_token_text(
		&mut self,
		token: String,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
	) {
		let secret = match SessionSecret::from_owner_input(token) {
			Ok(secret) => secret,
			Err(_) => {
				let message = "That token does not look like a Discord session token.";
				self.set_page(|page| {
					page.error = message.into();
					page.busy = false;
				});
				self.emit(to_controller, "error", message);
				return;
			}
		};
		self.submit_secret(secret, to_controller).await;
	}

	async fn submit_secret(
		&mut self,
		secret: SessionSecret,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
	) {
		self.set_page(|page| {
			page.busy = true;
			page.error.clear();
			page.status = "Checking your login…".into();
		});
		if let Err(message) = validate_user_token(&secret).await {
			self.set_page(|page| {
				page.error = message.clone();
				page.busy = false;
			});
			self.emit(to_controller, "error", &message);
			return;
		}
		self.submit_candidate(secret, to_controller);
	}

	fn captcha_needed(&mut self, to_controller: &std::sync::mpsc::Sender<AppMsg>) {
		self.set_page(|page| {
			page.busy = false;
			page.error = LOGIN_MESSAGE_CAPTCHA.into();
			page.status = "Password sign-in needs a verification Discord does not allow here.".into();
		});
		self.emit(to_controller, "needs_captcha", LOGIN_MESSAGE_CAPTCHA);
	}

	async fn handle_request(
		&mut self,
		request: PageRequest,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
		qr_tx: &mpsc::UnboundedSender<QrEvent>,
	) {
		if self.awaiting {
			return;
		}
		match request {
			PageRequest::Login { login, password } => {
				let api = match self.ensure_api() {
					Ok(api) => api,
					Err(message) => {
						self.set_page(|page| page.error = message.clone());
						self.emit(to_controller, "error", &message);
						return;
					}
				};
				self.set_page(|page| {
					page.busy = true;
					page.error.clear();
					page.status = "Signing in…".into();
				});
				match api.login(&login, &password, None).await {
					Ok(Step::Token(secret)) => {
						self.submit_candidate(secret, to_controller);
					}
					Ok(Step::Mfa(challenge)) => {
						let totp = challenge.totp;
						let sms = challenge.sms;
						let backup = challenge.backup;
						self.mfa = Some(challenge);
						self.set_page(|page| {
							page.busy = false;
							page.mfa = true;
							page.mfa_totp = totp;
							page.mfa_sms = sms;
							page.mfa_backup = backup;
							page.status = LOGIN_MESSAGE_MFA.into();
							page.error.clear();
						});
						self.emit(to_controller, "waiting", LOGIN_MESSAGE_MFA);
					}
					Ok(Step::Captcha(_)) => self.captcha_needed(to_controller),
					Err(error) => {
						let message = login_error_message(&error);
						self.set_page(|page| {
							page.busy = false;
							page.error = message.clone();
							page.status = "Sign-in was not completed.".into();
						});
						self.emit(to_controller, "error", &message);
					}
				}
			}
			PageRequest::Mfa { method, code } => {
				let Ok(api) = self.ensure_api() else {
					return;
				};
				let Some(challenge) = self.mfa.as_ref() else {
					self.set_page(|page| page.error = "Enter your password first.".into());
					return;
				};
				let method = match method.as_str() {
					"sms" => MfaMethod::Sms,
					"backup" => MfaMethod::Backup,
					_ => MfaMethod::Totp,
				};
				self.set_page(|page| {
					page.busy = true;
					page.error.clear();
				});
				match api.mfa(challenge, method, &code).await {
					Ok(secret) => {
						self.mfa = None;
						self.set_page(|page| {
							page.mfa = false;
						});
						self.submit_candidate(secret, to_controller);
					}
					Err(error) => {
						let message = login_error_message(&error);
						self.set_page(|page| {
							page.busy = false;
							page.error = message.clone();
						});
						self.emit(to_controller, "error", &message);
					}
				}
			}
			PageRequest::Sms => {
				let Ok(api) = self.ensure_api() else {
					return;
				};
				let Some(challenge) = self.mfa.as_ref() else {
					return;
				};
				match api.send_sms(challenge).await {
					Ok(()) => self.set_page(|page| {
						page.status = "SMS code sent. Enter it above.".into();
						page.error.clear();
					}),
					Err(error) => {
						let message = login_error_message(&error);
						self.set_page(|page| page.error = message.clone());
						self.emit(to_controller, "error", &message);
					}
				}
			}
			PageRequest::Token { token } => {
				self.submit_token_text(token, to_controller).await;
			}
			PageRequest::Cancel => {
				self.stop_session(to_controller);
			}
		}
		let _ = qr_tx;
	}

	fn handle_qr(
		&mut self,
		event: QrEvent,
		to_controller: &std::sync::mpsc::Sender<AppMsg>,
		qr_tx: &mpsc::UnboundedSender<QrEvent>,
	) {
		match event {
			QrEvent::Code(url) => {
				self.qr_url = url.clone();
				let svg = crate::login_page::qr_svg(&url).unwrap_or_default();
				self.set_page(|page| {
					page.qr_svg = svg.clone();
					page.qr_url = url.clone();
					page.status = LOGIN_MESSAGE_QR.into();
					page.error.clear();
				});
				if self.active {
					self.emit(to_controller, "waiting", LOGIN_MESSAGE_QR);
				}
			}
			QrEvent::Scanned(name) => {
				self.set_page(|page| {
					page.account = name
						.map(|name| format!("Scanned by {name} — confirm on your phone"))
						.unwrap_or_else(|| "Scanned — confirm on your phone".into());
					page.status = "Scanned! Confirm the login on your phone.".into();
				});
				if self.active {
					self.emit(
						to_controller,
						"waiting",
						"Scanned! Confirm the login on your phone.",
					);
				}
			}
			QrEvent::Token(secret) => {
				// Validate over REST before handing the token to the controller/Gateway.
				self.awaiting = true;
				self.set_page(|page| {
					page.busy = true;
					page.error.clear();
					page.status = "Checking your login…".into();
				});
				if self.active {
					self.emit(to_controller, "waiting", "Checking your login…");
				}
				let token_sender = to_controller.clone();
				let events = qr_tx.clone();
				tokio::spawn(async move {
					let result = validate_user_token(&secret).await;
					match result {
						Ok(()) => {
							let _ = token_sender.send(AppMsg::TokenCandidate { secret: Arc::new(secret) });
						}
						Err(message) => {
							let _ = events.send(QrEvent::Stopped {
								expired: false,
								message,
							});
						}
					}
				});
			}
			QrEvent::Captcha => self.captcha_needed(to_controller),
			QrEvent::Stopped { expired, message } => {
				if expired && self.active && !self.awaiting {
					self.set_page(|page| {
						page.status = "The QR code expired. Generating a new one…".into();
						page.qr_svg.clear();
						page.qr_url.clear();
					});
					if let Ok(api) = self.ensure_api() {
						self.start_qr(api, qr_tx.clone());
					}
					return;
				}
				self.awaiting = false;
				self.set_page(|page| {
					page.busy = false;
					page.error = message.clone();
				});
				if self.active {
					self.emit(to_controller, "error", &message);
				} else if !message.is_empty() {
					self.emit(to_controller, "error", &message);
				}
			}
		}
	}
}

fn login_error_message(error: &LoginError) -> String {
	match error {
		LoginError::UnsupportedMfa => {
			"This account only allows a security key or passkey. Use the QR code or paste a token instead.".into()
		}
		LoginError::UnsupportedCaptcha => LOGIN_MESSAGE_CAPTCHA.into(),
		other => other.to_string(),
	}
}

pub fn spawn(
	runtime: &tokio::runtime::Handle,
	to_controller: std::sync::mpsc::Sender<AppMsg>,
	auto_open: bool,
) -> LoginManager {
	let (tx, mut commands) = mpsc::unbounded_channel::<LoginCmd>();
	let (qr_tx, mut qr_rx) = mpsc::unbounded_channel::<QrEvent>();
	runtime.spawn(async move {
		let mut flow = Flow {
			active: false,
			page: None,
			requests: None,
			api: None,
			qr_task: None,
			qr_url: String::new(),
			page_url: String::new(),
			mfa: None,
			awaiting: false,
			done: false,
			auto_open,
		};
		loop {
			// Re-register the page request receiver when a page is open.
			let has_requests = flow.requests.is_some();
			tokio::select! {
				command = commands.recv() => {
					let Some(command) = command else { break; };
					match command {
						LoginCmd::Shutdown => break,
						LoginCmd::Open => {
							if flow.page.is_some() && !flow.done {
								// Page is already being served: report the current state and open
								// (or focus) the browser tab again.
								flow.active = true;
								let (state, message) = if !flow.qr_url.is_empty() {
									("waiting", LOGIN_MESSAGE_QR.to_owned())
								} else {
									("opened", "Sign-in page is open on your PC".to_owned())
								};
								flow.emit(&to_controller, state, &message);
								if flow.auto_open
									&& let Some(page) = &flow.page
								{
									open_browser(&page.url());
								}
								continue;
							}
							flow.stop_qr();
							flow.page = None;
							flow.requests = None;
							flow.mfa = None;
							flow.awaiting = false;
							flow.done = false;
							flow.active = true;
							if let Err(message) = flow.ensure_page() {
								flow.emit(&to_controller, "error", &message);
								continue;
							}
							let url = flow.page_url.clone();
							flow.emit(&to_controller, "opened", "Sign-in page opened on your PC");
							if flow.auto_open {
								open_browser(&url);
							}
							match flow.ensure_api() {
								Ok(api) => flow.start_qr(api, qr_tx.clone()),
								Err(message) => flow.emit(&to_controller, "error", &message),
							}
						}
						LoginCmd::Cancel => {
							flow.stop_session(&to_controller);
						}
						LoginCmd::Token { token } => {
							flow.submit_token_text(token, &to_controller).await;
						}
						LoginCmd::CandidateResult { ok, message } => {
							flow.candidate_result(ok, &message, &to_controller);
						}
					}
				}
				request = async {
					match flow.requests.as_mut() {
						Some(requests) => requests.recv().await,
						None => std::future::pending().await,
					}
				}, if has_requests => {
					if let Some(request) = request {
						flow.handle_request(request, &to_controller, &qr_tx).await;
					}
				}
				event = qr_rx.recv() => {
					if let Some(event) = event {
						flow.handle_qr(event, &to_controller, &qr_tx);
					}
				}
			}
		}
		flow.stop_qr();
	});
	LoginManager { tx }
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn login_error_messages_are_short_and_actionable() {
		let message = login_error_message(&LoginError::UnsupportedMfa);
		assert!(message.contains("QR") && message.contains("token"));
		assert_eq!(
			login_error_message(&LoginError::CaptchaRejected),
			LoginError::CaptchaRejected.to_string()
		);
		assert!(LOGIN_MESSAGE_CAPTCHA.len() < 200);
	}

	fn test_flow_with_page() -> (Flow, std::net::SocketAddr) {
		let (page_tx, requests) = mpsc::unbounded_channel();
		let page = LoginPage::start(page_tx).unwrap();
		let url = page.url();
		let authority = url
			.trim_start_matches("http://")
			.split('/')
			.next()
			.unwrap()
			.to_owned();
		let addr: std::net::SocketAddr = authority.parse().unwrap();
		let flow = Flow {
			active: true,
			page: Some(page),
			requests: Some(requests),
			api: None,
			qr_task: None,
			qr_url: String::new(),
			page_url: url,
			mfa: None,
			awaiting: false,
			done: false,
			auto_open: false,
		};
		(flow, addr)
	}

	fn reachable(addr: std::net::SocketAddr) -> bool {
		std::net::TcpStream::connect_timeout(&addr, Duration::from_millis(150)).is_ok()
	}

	#[test]
	fn page_server_stops_on_login_success_and_cancel() {
		let (tx, rx) = std::sync::mpsc::channel();
		// Success stops the page server and emits login idle.
		let (mut flow, addr) = test_flow_with_page();
		assert!(reachable(addr), "page must be served before success");
		assert!(flow.candidate_result(true, "", &tx));
		assert!(flow.page.is_none() && flow.requests.is_none());
		assert!(flow.page_url.is_empty());
		assert!(!reachable(addr), "page server must stop when sign-in succeeds");
		match rx.try_recv().unwrap() {
			AppMsg::Login(report) => {
				assert_eq!(report.state, "idle");
				assert!(report.url.is_empty());
			}
			_ => panic!("expected login report"),
		}
		// Cancel also stops the page server and emits idle.
		let (mut flow, addr) = test_flow_with_page();
		assert!(reachable(addr));
		flow.stop_session(&tx);
		assert!(flow.page.is_none());
		assert!(!reachable(addr), "page server must stop on cancel");
		match rx.try_recv().unwrap() {
			AppMsg::Login(report) => assert_eq!(report.state, "idle"),
			_ => panic!("expected login report"),
		}
		// A rejected candidate keeps the page open with the error.
		let (mut flow, addr) = test_flow_with_page();
		assert!(!flow.candidate_result(false, "Discord rejected that login.", &tx));
		assert!(flow.page.is_some());
		assert!(reachable(addr));
		match rx.try_recv().unwrap() {
			AppMsg::Login(report) => {
				assert_eq!(report.state, "error");
				assert_eq!(report.message, "Discord rejected that login.");
			}
			_ => panic!("expected login report"),
		}
	}
}
