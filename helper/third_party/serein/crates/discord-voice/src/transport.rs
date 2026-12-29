//! Audio-only Discord voice media loop (trimmed from Serein: no camera, video or screen share).
//!
//! PCM enters as 20 ms mono 48 kHz f32 frames on `capture` and mixed received audio leaves
//! as [`crate::PlaybackFrame`]s on `playback`. No audio device opens here.
use crate::{
	Controls, Frame, Status,
	activity::{Announcement, Speaking},
	crypto::{Dave, Encryption, Identity, MAX_MEMBERS, MAX_PACKET, MAX_SIGNAL, MODE},
	diagnostics::{Signal, Video},
};
use client_core::voice::VoiceConnection;
use futures_util::{SinkExt, StreamExt};
use opus2::{Application, Channels, Encoder, SoftClip};
use serde_json::{Value, json};
use std::{
	net::{IpAddr, SocketAddr},
	sync::{
		Arc,
		mpsc::{Receiver, SyncSender},
	},
	time::Duration,
};
use tokio::{
	net::UdpSocket,
	sync::watch,
	time::{Instant, MissedTickBehavior, timeout},
};
use tokio_tungstenite::{
	WebSocketStream,
	tungstenite::{Message, protocol::WebSocketConfig},
};
use zeroize::Zeroizing;
type Socket = WebSocketStream<wreq::Upgraded>;
/// Time a sole member gives the roster announcement before waiting for a peer.
const PEER_GRACE: Duration = Duration::from_millis(500);
const MAX_SIGNALS: u16 = 4 * MAX_MEMBERS as u16;

#[derive(Clone, Copy, PartialEq, Eq)]
enum MediaSecurity {
	Negotiating,
	Dave,
	StageTransportOnly,
}
impl MediaSecurity {
	fn is_transport_only(self) -> bool {
		self == Self::StageTransportOnly
	}
}

fn negotiation_timeout(
	hello: bool,
	transport: bool,
	key: bool,
	dave: &Dave,
	resuming: bool,
) -> &'static str {
	if resuming {
		"Discord voice resume acknowledgement timed out; rejoin the call"
	} else if !hello {
		"Discord voice Hello timed out; rejoin the call"
	} else if !transport {
		"Discord voice Ready timed out; rejoin the call"
	} else if !key {
		"Discord voice protocol selection timed out; no transport key was received"
	} else if dave.session.is_ready() && dave.transitioning() {
		"Discord DAVE transition execution timed out; no audio was enabled"
	} else {
		"Discord DAVE group negotiation timed out; no accepted commit or welcome was received"
	}
}

fn endpoint(raw: &str) -> Result<String, &'static str> {
	let raw = raw.trim();
	if raw.is_empty()
		|| raw.len() > 256
		|| raw
			.bytes()
			.any(|byte| byte.is_ascii_control() || byte.is_ascii_whitespace())
		|| raw.contains('@')
		|| raw.contains('?')
		|| raw.contains('#')
		|| raw.contains('\\')
	{
		return Err("Invalid Discord voice endpoint");
	}
	let address = if raw.contains("://") {
		raw.to_owned()
	} else if raw.starts_with("//") {
		format!("wss:{raw}")
	} else {
		format!("wss://{raw}")
	};
	let mut url = url::Url::parse(&address).map_err(|_| "Invalid Discord voice endpoint")?;
	let host = url.host_str().ok_or("Missing Discord voice host")?;
	if url.scheme() != "wss"
		|| !host.ends_with(".discord.media")
		|| url.username() != ""
		|| url.password().is_some()
	{
		return Err("Voice endpoint is outside Discord media");
	}
	url.set_query(Some("v=8"));
	Ok(url.into())
}
fn public_ip(ip: IpAddr) -> bool {
	match ip {
		IpAddr::V4(ip) => {
			!ip.is_private()
				&& !ip.is_loopback()
				&& !ip.is_link_local()
				&& !ip.is_broadcast()
				&& !ip.is_multicast()
				&& !ip.is_unspecified()
				&& !ip.is_documentation()
				&& ip.octets()[0] != 0
				&& ip.octets()[0] < 240
				&& !(ip.octets()[0] == 100 && (64..128).contains(&ip.octets()[1]))
		}
		IpAddr::V6(ip) => {
			let segments = ip.segments();
			!(ip.is_loopback()
				|| ip.is_unspecified()
				|| ip.is_multicast()
				|| (segments[0] & 0xfe00) == 0xfc00
				|| (segments[0] & 0xffc0) == 0xfe80)
		}
	}
}
async fn send(ws: &mut Socket, message: Message) -> Result<(), &'static str> {
	timeout(Duration::from_secs(5), ws.send(message))
		.await
		.map_err(|_| "Voice signaling write timed out")?
		.map_err(|_| "Voice signaling disconnected")
}
async fn json_send(ws: &mut Socket, value: Value) -> Result<(), &'static str> {
	send(ws, Message::Text(value.to_string().into())).await
}
/// Media datagrams are lossy by design. A full send buffer, a network roam or a stray
/// ICMP unreachable drops one packet; only a path that keeps failing for `UDP_OUTAGE`
/// ends the call.
const UDP_OUTAGE: Duration = Duration::from_secs(10);
#[derive(Default)]
struct UdpFailures(Option<Instant>);
impl UdpFailures {
	fn send(
		&mut self,
		socket: &UdpSocket,
		data: &[u8],
		outage: &'static str,
	) -> Result<(), &'static str> {
		self.try_send(socket, data, outage).map(|_| ())
	}
	fn try_send(
		&mut self,
		socket: &UdpSocket,
		data: &[u8],
		outage: &'static str,
	) -> Result<bool, &'static str> {
		if socket.try_send(data).is_ok() {
			self.0 = None;
			return Ok(true);
		}
		let now = Instant::now();
		if now.duration_since(*self.0.get_or_insert(now)) >= UDP_OUTAGE {
			return Err(outage);
		}
		Ok(false)
	}
}
/// Receive errors that describe one lost or rejected datagram rather than a dead socket.
fn transient_receive(error: &std::io::Error) -> bool {
	const WSAEMSGSIZE: i32 = 10040;
	matches!(
		error.kind(),
		std::io::ErrorKind::ConnectionReset
			| std::io::ErrorKind::ConnectionRefused
			| std::io::ErrorKind::Interrupted
	) || (cfg!(windows) && error.raw_os_error() == Some(WSAEMSGSIZE))
}
fn udp_keepalive(
	socket: &UdpSocket,
	failures: &mut UdpFailures,
	sequence: &mut u32,
) -> Result<(), &'static str> {
	*sequence = sequence.wrapping_add(1);
	let mut packet = [0x13, 0x37, 0xca, 0xfe, 0, 0, 0, 0];
	packet[4..].copy_from_slice(&sequence.to_le_bytes());
	failures.send(socket, &packet, "Voice UDP keepalive failed")
}
fn number(data: &Value, key: &str) -> Result<u64, &'static str> {
	data[key].as_u64().ok_or("Malformed voice signaling field")
}
fn id(data: &Value, key: &str) -> Result<u64, &'static str> {
	data[key]
		.as_str()
		.and_then(|v| v.parse().ok())
		.filter(|v| *v != 0)
		.ok_or("Malformed voice participant")
}
fn transition(data: &Value) -> Result<u16, &'static str> {
	u16::try_from(number(data, "transition_id")?).map_err(|_| "Invalid voice transition")
}
/// Announce a speaker unless the bounded source list is full: excess people stay unheard
/// instead of ending a large call.
fn announce_speaker(
	mixer: &mut crate::mixer::Mixer,
	user: u64,
	ssrc: u32,
) -> Result<(), &'static str> {
	match mixer.announce(user, ssrc) {
		Err(crate::mixer::SOURCE_BUDGET_EXCEEDED) => Ok(()),
		result => result,
	}
}
fn discovery_probe(ssrc: u32) -> [u8; 74] {
	let mut probe = [0; 74];
	probe[..4].copy_from_slice(&[0, 1, 0, 70]);
	probe[4..8].copy_from_slice(&ssrc.to_be_bytes());
	probe
}
fn discovery(packet: &[u8], ssrc: u32) -> Result<(IpAddr, u16), &'static str> {
	if packet.len() != 74 || packet[..4] != [0, 2, 0, 70] || packet[4..8] != ssrc.to_be_bytes() {
		return Err("Invalid voice UDP discovery reply");
	}
	let end = packet[8..72]
		.iter()
		.position(|b| *b == 0)
		.ok_or("Invalid voice discovery address")?;
	let address = std::str::from_utf8(&packet[8..8 + end])
		.map_err(|_| "Invalid voice discovery address")?
		.parse()
		.map_err(|_| "Invalid voice discovery address")?;
	let port = u16::from_be_bytes([packet[72], packet[73]]);
	if port == 0 {
		return Err("Invalid voice discovery port");
	}
	Ok((address, port))
}

/// Drop the control sender or abort this future to stop the socket, UDP, codecs and ephemeral keys.
/// PCM queues must contain at most eight 20 ms mono 48 kHz frames each. No audio device opens here.
pub async fn run(
	credentials: VoiceConnection,
	capture: Receiver<Frame>,
	playback: SyncSender<crate::PlaybackFrame>,
	controls: watch::Receiver<Controls>,
	emit: impl Fn(Status) -> Result<(), ()> + Send + 'static,
) -> Result<(), &'static str> {
	run_with_identity(
		credentials,
		capture,
		playback,
		controls,
		emit,
		Identity::generate(),
	)
	.await
}
/// Run voice media using a call-scoped identity shared with active Go Live streams.
pub async fn run_with_identity(
	credentials: VoiceConnection,
	capture: Receiver<Frame>,
	playback: SyncSender<crate::PlaybackFrame>,
	controls: watch::Receiver<Controls>,
	emit: impl Fn(Status) -> Result<(), ()> + Send + 'static,
	identity: Arc<Identity>,
) -> Result<(), &'static str> {
	let url = endpoint(&credentials.endpoint)?;
	crate::timer::isolated("serein-voice", move || {
		run_inner(
			credentials, capture, playback, controls, emit, identity, url, false,
		)
	})
	.await
}
async fn run_inner(
	credentials: VoiceConnection,
	capture: Receiver<Frame>,
	playback: SyncSender<crate::PlaybackFrame>,
	mut controls: watch::Receiver<Controls>,
	emit: impl Fn(Status) -> Result<(), ()>,
	identity: Arc<Identity>,
	url: String,
	local_test: bool,
) -> Result<(), &'static str> {
	let mut metrics = crate::diagnostics::Metrics::new(crate::diagnostics::Scope::Transport);
	emit(Status::Connecting).map_err(|_| "Call interface closed")?;
	let config = WebSocketConfig::default()
		.max_message_size(Some(MAX_SIGNAL))
		.max_frame_size(Some(MAX_SIGNAL))
		.write_buffer_size(0)
		.max_write_buffer_size(MAX_SIGNAL * 2);
	let mut ws = timeout(
		Duration::from_secs(15),
		client_core::fingerprint::websocket(&url, config),
	)
	.await
	.map_err(|_| "Voice connection timed out")?
	.map_err(|_| "Voice TLS connection failed")?;
	// Only voice-scoped credentials go to this validated endpoint; no account Authorization header.
	json_send(&mut ws,json!({"op":0,"d":{"server_id":credentials.guild.unwrap_or(credentials.channel).to_string(),"user_id":credentials.user.to_string(),"session_id":credentials.session.expose(),"token":credentials.token.expose(),"video":false,"streams":[],"max_dave_protocol_version":1}})).await?;
	let mut dave = Dave::with_identity(
		credentials.user.0,
		credentials.peer.map(|peer| peer.0),
		credentials.channel.0,
		identity,
	)?;
	let mut encryption: Option<Encryption> = None;
	let stage_allowed =
		credentials.stage && credentials.guild.is_some() && credentials.peer.is_none();
	let mut security = MediaSecurity::Negotiating;
	let mut stage_participant_overflow = false;
	let mut secured_at: Option<Instant> = None;
	let mut udp: Option<UdpSocket> = None;
	let mut next_udp_ping = Instant::now();
	let mut udp_ping_sequence = 0;
	let mut udp_failures = UdpFailures::default();
	let mut discovering = false;
	let mut discovery_deadline = Instant::now();
	let mut next_discovery_probe = Instant::now();
	let mut ssrc = 0u32;
	let mut mixer = crate::mixer::Mixer::default();
	let mut output = crate::limiter::Output::default();
	let mut seq_ack: i64 = -1;
	let mut heartbeat_ms: Option<u64> = None;
	let mut heartbeat_at = Instant::now();
	let mut awaiting_ack = None;
	let mut heartbeat_nonce = 0u64;
	let mut missed_acks = 0u8;
	let mut reconnect: Option<&'static str> = None;
	let mut deadline = Some(Instant::now() + Duration::from_secs(90));
	let mut ready_announced = false;
	let mut waiting_announced = false;
	let mut resuming = false;
	let mut resume_attempts = 0u8;
	let mut heard = false;
	let mut speaking = Speaking::default();
	let mut encoder = Encoder::new(48_000, Channels::Stereo, Application::Audio)
		.map_err(|_| "Opus encoder initialization failed")?;
	let mut microphone = {
		let control = *controls.borrow();
		crate::microphone::Encoding::new(control.microphone, control.channel_bitrate)
	};
	microphone.apply(&mut encoder)?;
	encoder
		.set_lsb_depth(24)
		.map_err(|_| "Opus LSB depth configuration failed")?;
	encoder
		.set_complexity(10)
		.map_err(|_| "Opus complexity configuration failed")?;
	encoder
		.set_max_bandwidth(opus2::Bandwidth::Fullband)
		.map_err(|_| "Opus bandwidth configuration failed")?;
	encoder
		.set_dtx(false)
		.map_err(|_| "Opus DTX configuration failed")?;
	let mut random = [0; 6];
	getrandom::fill(&mut random).map_err(|_| "Voice random initialization failed")?;
	let mut sequence = u16::from_be_bytes([random[0], random[1]]);
	let mut timestamp = u32::from_be_bytes(random[2..].try_into().unwrap());
	let mut packet = [0u8; MAX_PACKET + 1];
	let mut encoded = [0u8; 1275];
	let mut stereo = [0.0f32; 1_920];
	let mut soft_clip = SoftClip::new(Channels::Stereo);
	let mut tick = tokio::time::interval(Duration::from_millis(20));
	tick.set_missed_tick_behavior(MissedTickBehavior::Skip);
	let mut signal_window = Instant::now();
	let mut signal_count = 0u16;
	let mut capture_pacer = crate::capture::CapturePacer::default();
	let mut capture_at = Instant::now();
	let mut capture_enabled = false;
	let mut capture_reset = true;
	let mut local_activity = 0;
	let mut last_speakers = [0; 64];
	let mut speakers_at = Instant::now();
	loop {
		if let Some(reason) = reconnect.take() {
			if encryption.is_none() || resume_attempts >= 2 {
				return Err(reason);
			}
			resume_attempts += 1;
			resuming = true;
			ready_announced = false;
			waiting_announced = false;
			capture_reset = true;
			emit(Status::Latency(None)).map_err(|_| "Call interface closed")?;
			emit(if security.is_transport_only() {
				Status::Connecting
			} else {
				Status::Securing
			})
			.map_err(|_| "Call interface closed")?;
			deadline = Some(Instant::now() + Duration::from_secs(30));
			heartbeat_ms = None;
			awaiting_ack = None;
			missed_acks = 0;
			let config = WebSocketConfig::default()
				.max_message_size(Some(MAX_SIGNAL))
				.max_frame_size(Some(MAX_SIGNAL))
				.write_buffer_size(0)
				.max_write_buffer_size(MAX_SIGNAL * 2);
			let replacement = timeout(
				Duration::from_secs(15),
				client_core::fingerprint::websocket(&url, config),
			)
			.await
			.map_err(|_| "Voice resume timed out; rejoin the call")?
			.map_err(|_| "Voice resume failed; rejoin the call")?;
			ws = replacement;
			json_send(&mut ws,json!({"op":7,"d":{"server_id":credentials.guild.unwrap_or(credentials.channel).to_string(),"session_id":credentials.session.expose(),"token":credentials.token.expose(),"seq_ack":seq_ack}})).await?;
		}
		tokio::select! {
				   changed=controls.changed()=>{ if changed.is_err(){return Ok(());} },
				   _=tick.tick()=>{
					   let now=Instant::now();
					   if deadline.is_some_and(|d|now>=d) {return Err(negotiation_timeout(heartbeat_ms.is_some(),udp.is_some(),encryption.is_some(),&dave,resuming));}
					   if discovering && now>=discovery_deadline {return Err("Discord voice UDP discovery timed out; check the network firewall");}
					   if discovering && now>=next_discovery_probe && let Some(socket)=&udp {
						   udp_failures.try_send(socket,&discovery_probe(ssrc),"Voice UDP discovery failed")?;
						   next_discovery_probe=now+Duration::from_secs(1);
					   }
					   if !discovering && now>=next_udp_ping && let Some(socket)=&udp {
						   udp_keepalive(socket,&mut udp_failures,&mut udp_ping_sequence)?;
						   next_udp_ping=now+Duration::from_secs(5);
					   }
					   if let Some(interval)=heartbeat_ms && now>=heartbeat_at {
						   if awaiting_ack.is_some() {
							   missed_acks+=1;
							   if missed_acks>=2 {reconnect=Some("Discord voice heartbeat was not acknowledged; rejoin the call");continue;}
						   }
						   heartbeat_nonce=heartbeat_nonce.wrapping_add(1);
						   let sent_at=Instant::now();
						   json_send(&mut ws,json!({"op":3,"d":{"t":heartbeat_nonce,"seq_ack":seq_ack}})).await?;
						   awaiting_ack=Some((heartbeat_nonce,sent_at));heartbeat_at=now+Duration::from_millis(interval);
					   }
					   let transport_only=security.is_transport_only();
					   if !transport_only && secured_at.is_some_and(|at| now>=at+PEER_GRACE) && !discovering && !resuming && dave.should_wait_for_peer() {dave.enter_sole_member_waiting()?;}
					   let enabled=(transport_only || dave.ready) && encryption.is_some() && !discovering && !resuming;
					   let waiting=!transport_only && dave.waiting && encryption.is_some() && !discovering && !resuming;
					   if (!enabled && ready_announced) || (!waiting && waiting_announced) {ready_announced=false;waiting_announced=false;emit(if transport_only {Status::Connecting} else {Status::Securing}).map_err(|_|"Call interface closed")?;}
					   if waiting && !waiting_announced {deadline=None;waiting_announced=true;emit(Status::WaitingForPeer).map_err(|_|"Call interface closed")?;}
					   if !waiting {waiting_announced=false;}
					   if enabled && !ready_announced {
						   deadline=None;ready_announced=true;
						   let privacy_code=(!transport_only).then(||dave.session.voice_privacy_code().unwrap_or_default().into());
						   emit(Status::Ready{privacy_code}).map_err(|_|"Call interface closed")?;
					   }
					   let control=*controls.borrow();
					   let wanted=crate::microphone::Encoding::new(control.microphone,control.channel_bitrate);
					   if wanted!=microphone {wanted.apply(&mut encoder)?;microphone=wanted;}
					   // Preserve ordinary callback batches. Only a real stall (four packet
					   // intervals) discards queued speech; mute/security gates always flush.
					   let resumed_capture = enabled && (!capture_enabled || capture_reset);
					   let stalled = !resumed_capture && now.duration_since(capture_at) >= Duration::from_millis(80);
					   capture_at = now;
					   capture_enabled = enabled;
					   capture_reset = false;
					   let latest=if waiting {
						   capture_pacer.preview(&capture)
					   } else {
						   capture_pacer.next(&capture,enabled && !control.muted && !control.deafened,stalled)
					   };
					   local_activity=if (enabled || waiting) && !control.muted && !control.deafened && !stalled {
						   crate::activity::hold_at(latest.as_ref().map_or(0.0, |frame| frame.iter().filter(|s| s.is_finite()).map(|s| s*s).sum()),local_activity,control.activity_threshold_db)
					   } else {0};
					   let active=enabled && !control.muted && !control.deafened && latest.is_some();
					   match speaking.tick(active,local_activity,control.push_to_talk) {
						   Some(Announcement::Start) => json_send(&mut ws,json!({"op":5,"d":{"speaking":1,"delay":0,"ssrc":ssrc}})).await?,
						   Some(Announcement::Stop) => json_send(&mut ws,json!({"op":5,"d":{"speaking":0,"delay":0,"ssrc":ssrc}})).await?,
						   None => {}
					   }
					   if enabled && (active || speaking.tail()) {
						   let start = metrics.start();
						   let data=if active {
							   let frame=latest.unwrap();
							   for (sample, pair) in frame.iter().zip(stereo.as_chunks_mut::<2>().0) {
								   let sample = if sample.is_finite() {sample.clamp(-1.0,1.0)} else {0.0};
								   pair[0] = sample;
								   pair[1] = sample;
							   }
							   soft_clip.apply(&mut stereo);
							   let length=encoder.encode_float(&stereo,&mut encoded).map_err(|_|"Opus encoding failed")?;
								   if transport_only {
									   encoded[..length].to_vec()
								   } else {
									   dave.session.encrypt_opus(&encoded[..length]).map_err(|_|"DAVE audio encryption failed")?.into_owned()
								   }
							   } else {davey::OPUS_SILENCE_PACKET.to_vec()};
						   let mut header=[0;12];header[0]=0x80;header[1]=120;header[2..4].copy_from_slice(&sequence.to_be_bytes());header[4..8].copy_from_slice(&timestamp.to_be_bytes());header[8..12].copy_from_slice(&ssrc.to_be_bytes());
						   let wire=encryption.as_mut().ok_or("Missing voice transport key")?.seal(&header,&data)?;
						   metrics.finish(crate::diagnostics::Stage::Encode, start);
						   if let Some(socket)=&udp {udp_failures.send(socket,&wire,"Voice UDP send failed")?;}
						   sequence=sequence.wrapping_add(1);
						   if speaking.sent(active) {json_send(&mut ws,json!({"op":5,"d":{"speaking":0,"delay":0,"ssrc":ssrc}})).await?;}
					   }
					   timestamp=timestamp.wrapping_add(960);
					   let mut drops = 0;
					   if enabled && !control.deafened {
						   if stalled {mixer.clear();output.reset();}
						   let start = metrics.start();
						   let (frame,remote_audio)=mixer.pop_with_volumes(&control.user_volumes);
						   // Speaker volume precedes the limiter so boosting it cannot clip on the device.
						   let frame=output.process(frame.map(crate::PlaybackFrame::from),control.output_volume);
						   metrics.finish(crate::diagnostics::Stage::Mix, start);
						   if let Some(frame)=frame {drops = u64::from(playback.try_send(frame).is_err());}
						   if !heard && remote_audio {heard=true;emit(Status::RemoteAudio).map_err(|_|"Call interface closed")?;}
					   } else {mixer.clear();output.reset();}
					   metrics.poll(false, drops, stalled, 0);
					   if now >= speakers_at {
						   let mut users=[0;64];
						   users[0]=if local_activity>0 {credentials.user.0} else {0};
						   for (slot,user) in users[1..].iter_mut().zip(mixer.speaking()) {*slot=user;}
						   if users != last_speakers {
							   emit(Status::Speaking(Box::new(users))).map_err(|_|"Call interface closed")?;
							   last_speakers=users;
						   }
						   speakers_at=now+Duration::from_millis(100);
					   }
				   },
				   result=async {match &udp {Some(socket)=>socket.recv(&mut packet).await,None=>std::future::pending().await}}=>{
					   let length=match result {Ok(length)=>length,Err(error) if transient_receive(&error)=>continue,Err(_)=>return Err("Voice UDP receive failed")};
					   if length>MAX_PACKET {continue;}
					   if discovering {
						   let Ok((address,port))=discovery(&packet[..length],ssrc) else {continue;};
						   json_send(&mut ws,json!({"op":1,"d":{"protocol":"udp","data":{"address":address.to_string(),"port":port,"mode":MODE},"codecs":[{"name":"opus","type":"audio","priority":1000,"payload_type":120}]}})).await?;
						   discovering=false;continue;
					   }
					   let Some(crypto)=&encryption else{continue;};
					   if crypto.open_rtcp(&packet[..length]).is_some() {continue;}
					   let start = metrics.start();
					   let Some(rtp)=crypto.open(&packet[..length]) else{metrics.video(Video::OpenFailed,1);continue;};
					   let transport_only=security.is_transport_only();
					   let media_ready=transport_only || dave.ready;
					   if rtp.payload_type!=120 {continue;}
					   let (source,seq,frame)=(rtp.ssrc,rtp.sequence,rtp.payload);
					   let Some(user)=mixer.user(source) else{continue;};
					   if !media_ready || (!transport_only && !dave.contains(user)) || controls.borrow().deafened {continue;}
					   let opus=if transport_only {
						   frame
					   } else {
						   let Ok(opus)=dave.session.decrypt(user,davey::MediaType::AUDIO,&frame) else{continue;};
						   opus
					   };
					   mixer.push(source,seq,opus);
					   metrics.finish(crate::diagnostics::Stage::Receive, start);
				   },
				   event=ws.next()=>{
					   let event=match event {
						   Some(Ok(message)) if !matches!(&message, Message::Close(Some(frame)) if u16::from(frame.code)==4015)=>message,
						   _=>{reconnect=Some("Voice socket failed; rejoin the call");continue;}
					   };
					   if signal_window.elapsed()>Duration::from_secs(1){signal_window=Instant::now();signal_count=0;}
					   signal_count+=1;if signal_count>MAX_SIGNALS{return Err("Voice signaling exceeded the bounded processing rate");}
					   match event {
						   Message::Text(text)=>{
							   let mut event:Value=serde_json::from_str(&text).map_err(|_|"Invalid voice JSON")?;
							   if let Some(seq)=event["seq"].as_i64(){seq_ack=seq;}
							   let op=number(&event,"op")?;let data=&mut event["d"];
							   metrics.signal(Signal::Text,1);
							   metrics.signal(signal_of(op),1);
							   match op {
								   8=>{
									   let interval=data["heartbeat_interval"].as_f64().filter(|v|v.is_finite() && *v>=100.0 && *v<=120_000.0).ok_or("Invalid voice heartbeat interval")? as u64;
									   if !(100..=120000).contains(&interval) || heartbeat_ms.is_some(){return Err("Invalid voice heartbeat negotiation");}
									   heartbeat_ms=Some(interval.min(5000));heartbeat_at=Instant::now();
								   },
								   6=>if let Some((sent_nonce,sent_at))=awaiting_ack
									   && acknowledges(Some(sent_nonce),missed_acks,data["t"].as_u64()) {
									   if data["t"].as_u64()==Some(sent_nonce) {
										   emit(Status::Latency(Some(sent_at.elapsed()))).map_err(|_|"Call interface closed")?;
									   }
									   awaiting_ack=None;missed_acks=0;
									   if !resuming {resume_attempts=0;}
								   },
								   2=>{
									   if udp.is_some(){return Err("Unexpected voice transport replacement; rejoin the call");}
									   ssrc=u32::try_from(number(data,"ssrc")?).map_err(|_|"Invalid voice SSRC")?;
									   let address:IpAddr=data["ip"].as_str().ok_or("Missing voice server address")?.parse().map_err(|_|"Invalid voice server address")?;
									   if !public_ip(address) && !(cfg!(test) && local_test && address.is_loopback()){return Err("Voice server advertised a nonpublic address");}
									   let port=u16::try_from(number(data,"port")?).ok().filter(|p|*p>0).ok_or("Invalid voice server port")?;
									   if !data["modes"].as_array().is_some_and(|m|m.iter().any(|m|m.as_str()==Some(MODE))){return Err("Required voice transport encryption is unavailable");}
									   let socket=UdpSocket::bind(if address.is_ipv4(){"0.0.0.0:0"}else{"[::]:0"}).await.map_err(|_|"Could not bind voice UDP socket")?;
									   socket.connect(SocketAddr::new(address,port)).await.map_err(|_|"Could not connect voice UDP socket")?;
									   socket.send(&discovery_probe(ssrc)).await.map_err(|_|"Voice UDP discovery failed")?;
									   let now=Instant::now();
									   udp=Some(socket);discovering=true;discovery_deadline=now+Duration::from_secs(8);next_discovery_probe=now+Duration::from_secs(1);
									   emit(Status::Discovering).map_err(|_|"Call interface closed")?;
								   },
								   4=>{
									   if encryption.is_some() || udp.is_none() || discovering {return Err("Unexpected voice session description");}
									   if data["mode"].as_str()!=Some(MODE){return Err(if stage_allowed {"Required voice transport encryption was not negotiated"} else {"Required DAVE version 1 encryption was not negotiated"});}
									   security=match data["dave_protocol_version"].as_u64() {
										   Some(1)=>{
											   if stage_participant_overflow {return Err(client_core::voice::CALL_FULL);}
											   MediaSecurity::Dave
										   },
										   Some(0) if stage_allowed=>MediaSecurity::StageTransportOnly,
										   _=>return Err("Required DAVE version 1 encryption was not negotiated"),
									   };
									   let values=data["secret_key"].take();let values=values.as_array().ok_or("Missing voice transport key")?;
									   if values.len()!=32{return Err("Invalid voice transport key");}
									   let mut key=Zeroizing::new([0;32]);for (out,v) in key.iter_mut().zip(values){*out=v.as_u64().and_then(|v|u8::try_from(v).ok()).ok_or("Invalid voice transport key")?;}
									   encryption=Some(Encryption::new(&key));secured_at=Some(Instant::now());
									   json_send(&mut ws,json!({"op":5,"d":{"speaking":0,"delay":0,"ssrc":ssrc}})).await?;
									   if !security.is_transport_only() {
										   send(&mut ws,Message::Binary(dave.key_package()?.into())).await?;
									   }
									   emit(Status::TransportReady).map_err(|_|"Call interface closed")?;
									   if !security.is_transport_only() {
										   emit(Status::Securing).map_err(|_|"Call interface closed")?;
									   }
								   },
								   5=>{
									   let user=id(data,"user_id")?;
									   let allow_unlisted=security.is_transport_only() || (stage_allowed && (stage_participant_overflow || security==MediaSecurity::Negotiating));
									   if user!=credentials.user.0 && (allow_unlisted || dave.contains(user)) {let value=u32::try_from(number(data,"ssrc")?).map_err(|_|"Invalid voice SSRC")?;if value!=0 {announce_speaker(&mut mixer,user,value)?;}}
								   },
								   11=>{
									   if security.is_transport_only()
										   || (stage_allowed
											   && security==MediaSecurity::Negotiating
											   && stage_participant_overflow)
									   {
										   continue;
									   }
									   let ids=data["user_ids"].as_array().ok_or("Missing voice participants")?;
									   if ids.len()>MAX_MEMBERS {
										   if stage_allowed && security==MediaSecurity::Negotiating {
											   stage_participant_overflow=true;
											   continue;
										   }
										   return Err(client_core::voice::CALL_FULL);
									   }
									   let ids=ids.iter().map(|v|v.as_str().and_then(|v|v.parse::<u64>().ok()).filter(|v|*v!=0).ok_or("Malformed voice participant")).collect::<Result<Vec<_>,_>>()?;
									   let was_ready=dave.ready;
									   let connected=match dave.connect(&ids) {
										   Ok(changed)=>changed,
										   Err(client_core::voice::CALL_FULL) if stage_allowed && security==MediaSecurity::Negotiating=>{
											   stage_participant_overflow=true;
											   continue;
										   },
										   Err(error)=>return Err(error),
									   };
									   if connected {
										   if was_ready {
											   dave.ready=true;
										   } else {
											   deadline=Some(Instant::now()+Duration::from_secs(90));
											   capture_reset=true;
											   mixer.clear();
										   }
									   }
								   },
								   13=>{
									   let user=id(data,"user_id")?;mixer.remove(user);
									   if security.is_transport_only() {
										   if user==credentials.user.0 {return Err(DISCONNECTED_BY_DISCORD);}
										   continue;
									   }
									   let was_group_member=dave.is_group_member(user);
									   let was_ready=dave.ready;
									   if dave.disconnect(user)? {
										   if security==MediaSecurity::Negotiating {
											   continue;
										   }
										   if dave.alone() {
											   capture_reset=true;
											   mixer.clear();
											   dave.enter_sole_member_waiting()?;
											   deadline=None;
											   waiting_announced=true;
											   ready_announced=false;
											   emit(Status::WaitingForPeer).map_err(|_|"Call interface closed")?;
										   } else if was_ready {
											   dave.ready=true;
											   deadline=None;
										   } else if was_group_member {
											   deadline=Some(Instant::now()+Duration::from_secs(30));
											   capture_reset=true;
											   mixer.clear();
										   }
									   }
								   },
								   21=>{
									   if security.is_transport_only() {return Err("Unexpected DAVE signaling in transport-only Stage session");}
									   if number(data,"protocol_version")?!=1 {return Err("Discord requested a voice encryption downgrade; call stopped");}
									   capture_reset=true;
									   let id = transition(data)?;
									   dave.prepare_protocol(id)?;
									   if id == 0 {
										   if dave.session.is_ready(){
											   dave.execute(0)?;
										   } else if dave.alone(){
											   dave.enter_sole_member_waiting()?;
											   deadline=None;
											   waiting_announced=true;
											   ready_announced=false;
											   emit(Status::WaitingForPeer).map_err(|_|"Call interface closed")?;
										   } else {
											   dave.pending_protocol=None;dave.ready=false;
										   }
									   } else {
										   json_send(&mut ws,json!({"op":23,"d":{"transition_id":id}})).await?;
									   }
								   },
								   22=>{
									   if security.is_transport_only() {return Err("Unexpected DAVE signaling in transport-only Stage session");}
									   dave.execute(transition(data)?)?;
									   ready_announced=false;
								   },
								   24=>{
									   if security.is_transport_only() {return Err("Unexpected DAVE signaling in transport-only Stage session");}
									   if number(data,"protocol_version")?!=1 {return Err("Unsupported DAVE protocol version; call stopped");}
									   if number(data,"epoch")?==1 {capture_reset=true;dave.reinitialize()?;deadline=Some(Instant::now()+Duration::from_secs(30));send(&mut ws,Message::Binary(dave.key_package()?.into())).await?;}
								   },
								   9=>{
									   if !resuming{return Err("Unexpected voice resumption");}
									   json_send(&mut ws,json!({"op":5,"d":{"speaking":0,"delay":0,"ssrc":ssrc}})).await?;
									   speaking=Speaking::default();
									   resuming=false;
								   },
								   12=>{
									   let user=id(data,"user_id")?;
									   let allow_unlisted=security.is_transport_only() || (stage_allowed && (stage_participant_overflow || security==MediaSecurity::Negotiating));
									   if user!=credentials.user.0 && (allow_unlisted || dave.contains(user)) {
										   if let Some(value)=data["audio_ssrc"].as_u64().and_then(|v|u32::try_from(v).ok()).filter(|v|*v!=0) {announce_speaker(&mut mixer,user,value)?;}
									   }
								   },
								   14..=20=>{},
								   _=>return Err("Unsupported voice signaling opcode; call stopped"),
							   }
						   },
						   Message::Binary(bytes)=>{
							   if security.is_transport_only() {return Err("Unexpected DAVE signaling in transport-only Stage session");}
							   if bytes.len()<3 {return Err("Truncated DAVE signaling");}
							   seq_ack=i64::from(u16::from_be_bytes([bytes[0],bytes[1]]));
							   let opcode=bytes[2];let data=&bytes[3..];

							   match opcode {
								   25=>dave.session.set_external_sender(data).map_err(|_|"DAVE external sender validation failed")?,
								   27=>{
									   if let Some(response)=dave.proposals(data)? {send(&mut ws,Message::Binary(response.into())).await?;}
								   },
								   29|30=>{
									   let mut ignored_commit=false;
									   match dave.group_changed(opcode,data){
										   Ok(Some(id))=>{ready_announced=false;waiting_announced=false;if id!=0 {json_send(&mut ws,json!({"op":23,"d":{"transition_id":id}})).await?;}},Ok(None)=>{ignored_commit=true;},
										   Err(_)=>{
											   if data.len()<2 {return Err("Truncated DAVE transition");}
											   let id=u16::from_be_bytes([data[0],data[1]]);
											   json_send(&mut ws,json!({"op":31,"d":{"transition_id":id}})).await?;
											   dave.reset()?;send(&mut ws,Message::Binary(dave.key_package()?.into())).await?;
											   capture_reset=true;mixer.clear();
											   deadline=Some(Instant::now()+Duration::from_secs(30));
											   emit(Status::Securing).map_err(|_|"Call interface closed")?;
										   }
									   }
									   if ignored_commit {} else if dave.ready {
										   deadline=None;
									   } else {
										   capture_reset=true;mixer.clear();
										   deadline=Some(Instant::now()+Duration::from_secs(30));
										   emit(Status::Securing).map_err(|_|"Call interface closed")?;
									   }
								   },
								   _=>return Err("Unsupported DAVE opcode; call stopped"),
							   }
						   },
						   Message::Ping(data)=>send(&mut ws,Message::Pong(data)).await?,
						   Message::Close(Some(frame)) if matches!(u16::from(frame.code),4014|4021|4022)=>return Err(DISCONNECTED_BY_DISCORD),
						   Message::Close(_)=>return Err("Discord voice connection closed; rejoin the call"),
						   Message::Pong(_)=>{},
						   _=>return Err("Unsupported voice websocket frame"),
					   }
				   }
			   }
	}
}

pub use crate::crypto::DISCONNECTED_BY_DISCORD;

/// Whether a heartbeat acknowledgement names the latest outstanding nonce or one of the
/// `missed` heartbeats sent before it; a late acknowledgement still proves liveness.
fn acknowledges(awaiting: Option<u64>, missed: u8, nonce: Option<u64>) -> bool {
	awaiting
		.zip(nonce)
		.is_some_and(|(latest, nonce)| latest.wrapping_sub(nonce) <= u64::from(missed))
}

/// Maps a voice signaling opcode to its diagnostics slot.
fn signal_of(op: u64) -> Signal {
	match op {
		2 => Signal::Ready,
		4 => Signal::Session,
		11 => Signal::Clients,
		12 => Signal::Sender,
		21 => Signal::PrepareTransition,
		22 => Signal::ExecuteTransition,
		24 => Signal::PrepareEpoch,
		_ => Signal::Other,
	}
}
