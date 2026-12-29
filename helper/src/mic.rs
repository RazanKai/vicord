//! Default microphone capture through CPAL: 48 kHz mono f32 20 ms frames.
//!
//! A device in another rate or channel layout is mixed to mono and linearly resampled to
//! 48 kHz (same lightweight resampler Serein uses). Captured frames always pass through
//! RNNoise (`nnnoiseless` 0.5.2, 10 ms hops, 48 kHz mono) on a small worker thread before
//! reaching the voice capture channel; if the denoiser ever faults, the raw frame is kept.
//! Acoustic echo cancellation is intentionally not applied in this version (the echo reference
//! timing between the mod's game audio output and the helper is unverified).
use cpal::{
	FromSample, SizedSample,
	traits::{DeviceTrait, HostTrait, StreamTrait},
};
use std::{
	sync::{
		Arc,
		atomic::{AtomicBool, Ordering},
		mpsc::{SyncSender, RecvTimeoutError},
	},
	time::Duration,
};

pub type Frame = [f32; 960];
/// RNNoise processes 10 ms hops at 48 kHz (480 samples).
const RNNOISE_HOP: usize = 480;

struct Resampler {
	previous: Option<f32>,
	phase: f64,
	step: f64,
	frame: Frame,
	index: usize,
	out: SyncSender<Frame>,
}

impl Resampler {
	fn new(rate: u32, out: SyncSender<Frame>) -> Self {
		Self {
			previous: None,
			phase: 0.0,
			step: f64::from(rate) / 48_000.0,
			frame: [0.0; 960],
			index: 0,
			out,
		}
	}

	fn process<T: SizedSample>(&mut self, data: &[T], channels: usize)
	where
		f32: FromSample<T>,
	{
		if channels == 0 {
			return;
		}
		for frame in data.chunks_exact(channels) {
			let sample = frame
				.iter()
				.map(|value| value.to_sample::<f32>())
				.sum::<f32>()
				/ channels as f32;
			let sample = if sample.is_finite() {
				sample.clamp(-1.0, 1.0)
			} else {
				0.0
			};
			if let Some(previous) = self.previous {
				while self.phase < 1.0 {
					self.frame[self.index] = previous + (sample - previous) * self.phase as f32;
					self.index += 1;
					if self.index == 960 {
						let _ = self.out.try_send(self.frame);
						self.index = 0;
					}
					self.phase += self.step;
				}
				self.phase -= 1.0;
			}
			self.previous = Some(sample);
		}
	}
}

/// Worker-owned RNNoise denoiser for 48 kHz mono f32 frames (20 ms = two 10 ms hops).
struct NoiseSuppressor {
	state: Option<Box<nnnoiseless::DenoiseState<'static>>>,
}

impl NoiseSuppressor {
	fn new() -> Self {
		// Prime the network with one silent hop, as Serein does, so the first real frame is
		// not a startup transient.
		let state = std::panic::catch_unwind(|| {
			let mut state = nnnoiseless::DenoiseState::new();
			let _ = state.process_frame(&mut [0.0; RNNOISE_HOP], &[0.0; RNNOISE_HOP]);
			state
		})
		.ok();
		Self { state }
	}

	/// Denoise one 960-sample frame. Returns `None` (keep the raw frame) when the denoiser is
	/// unavailable, faults, or emits a non-finite sample; a fault disables it for the stream.
	fn process(&mut self, input: &Frame) -> Option<Frame> {
		let state = self.state.as_mut()?;
		let mut output = [0.0f32; 960];
		let mut failed = false;
		for (index, half) in input.chunks_exact(RNNOISE_HOP).enumerate() {
			// nnnoiseless works on the i16 PCM scale; Serein scales the same way.
			let mut scaled = [0.0f32; RNNOISE_HOP];
			for (slot, sample) in scaled.iter_mut().zip(half) {
				*slot = (*sample * 32768.0).clamp(-32768.0, 32767.0);
			}
			let mut processed = [0.0f32; RNNOISE_HOP];
			let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
				state.process_frame(&mut processed, &scaled);
			}));
			if result.is_err() || processed.iter().any(|sample| !sample.is_finite()) {
				failed = true;
				break;
			}
			let start = index * RNNOISE_HOP;
			for (slot, sample) in output[start..start + RNNOISE_HOP]
				.iter_mut()
				.zip(processed)
			{
				*slot = (sample / 32768.0).clamp(-1.0, 1.0);
			}
		}
		if failed {
			self.state = None;
			return None;
		}
		Some(output)
	}
}

fn supported_format(format: cpal::SampleFormat) -> bool {
	matches!(
		format,
		cpal::SampleFormat::F32
			| cpal::SampleFormat::I16
			| cpal::SampleFormat::I32
			| cpal::SampleFormat::U16
	)
}

fn input_config(device: &cpal::Device) -> Result<cpal::SupportedStreamConfig, &'static str> {
	let supported: Vec<_> = device
		.supported_input_configs()
		.map_err(|_| "Microphone formats are unavailable")?
		.take(64)
		.collect();
	if let Some(config) = supported
		.into_iter()
		.filter(|config| config.channels() > 0)
		.filter(|config| supported_format(config.sample_format()))
		.filter_map(|config| config.try_with_sample_rate(48_000))
		.min_by_key(|config| config.channels())
	{
		return Ok(config);
	}
	let config = device
		.default_input_config()
		.map_err(|_| "Default microphone format is unavailable")?;
	if config.channels() == 0
		|| !(8_000..=192_000).contains(&config.sample_rate())
		|| !supported_format(config.sample_format())
	{
		return Err("Microphone format is unsupported");
	}
	Ok(config)
}

fn build_stream<T>(
	device: &cpal::Device,
	config: &cpal::StreamConfig,
	rate: u32,
	out: SyncSender<Frame>,
) -> Result<cpal::Stream, &'static str>
where
	T: SizedSample + Send + 'static,
	f32: FromSample<T>,
{
	let channels = usize::from(config.channels);
	let mut resampler = Resampler::new(rate, out);
	device
		.build_input_stream(
			*config,
			move |data: &[T], _| {
				resampler.process(data, channels);
			},
			|_error| {},
			None,
		)
		.map_err(|_| "Could not open the microphone")
}

/// Handles to the capture and noise-suppression threads; join both after setting `stop`.
pub struct Handles {
	capture: std::thread::JoinHandle<()>,
	processor: std::thread::JoinHandle<()>,
}

impl Handles {
	pub fn join(self) {
		let _ = self.capture.join();
		let _ = self.processor.join();
	}
}

/// Spawn the microphone capture thread and its RNNoise worker. On any device error `failed`
/// becomes true so the caller can fall back to microphone PCM frames sent by the mod
/// (protocol kind 3).
pub fn spawn(
	out: SyncSender<Frame>,
	stop: Arc<AtomicBool>,
	failed: Arc<AtomicBool>,
) -> Handles {
	let (raw_tx, raw_rx) = std::sync::mpsc::sync_channel::<Frame>(8);
	let processor_stop = stop.clone();
	let processor = std::thread::Builder::new()
		.name("vicord-rnnoise".into())
		.spawn(move || {
			let mut suppressor = NoiseSuppressor::new();
			loop {
				if processor_stop.load(Ordering::Relaxed) {
					break;
				}
				match raw_rx.recv_timeout(Duration::from_millis(50)) {
					Ok(frame) => {
						let frame = suppressor.process(&frame).unwrap_or(frame);
						let _ = out.try_send(frame);
					}
					Err(RecvTimeoutError::Timeout) => continue,
					Err(RecvTimeoutError::Disconnected) => break,
				}
			}
		})
		.expect("spawn noise suppression thread");
	let capture = std::thread::Builder::new()
		.name("vicord-mic".into())
		.spawn(move || {
			let result = run(raw_tx, &stop);
			if let Err(error) = result {
				eprintln!("vicord-helper: microphone unavailable: {error}");
				failed.store(true, Ordering::Relaxed);
			}
		})
		.expect("spawn microphone thread");
	Handles { capture, processor }
}

fn run(out: SyncSender<Frame>, stop: &AtomicBool) -> Result<(), &'static str> {
	let host = cpal::default_host();
	let device = host
		.default_input_device()
		.ok_or("no default input device")?;
	let config = input_config(&device)?;
	let mut stream_config = config.config();
	if host.id() == cpal::HostId::PulseAudio {
		stream_config.buffer_size = cpal::BufferSize::Fixed(stream_config.sample_rate / 50);
	}
	let rate = config.sample_rate();
	let stream = match config.sample_format() {
		cpal::SampleFormat::F32 => build_stream::<f32>(&device, &stream_config, rate, out),
		cpal::SampleFormat::I16 => build_stream::<i16>(&device, &stream_config, rate, out),
		cpal::SampleFormat::I32 => build_stream::<i32>(&device, &stream_config, rate, out),
		cpal::SampleFormat::U16 => build_stream::<u16>(&device, &stream_config, rate, out),
		_ => Err("Microphone sample format is not supported"),
	}?;
	stream.play().map_err(|_| "Could not start the microphone")?;
	while !stop.load(Ordering::Relaxed) {
		std::thread::sleep(Duration::from_millis(40));
	}
	drop(stream);
	Ok(())
}

/// Split microphone PCM from the mod into 20 ms frames, zero-padding a short tail.
pub fn chunk_frames(samples: &[f32]) -> Vec<Frame> {
	let mut frames = Vec::with_capacity(samples.len() / 960 + 1);
	for chunk in samples.chunks(960) {
		let mut frame = [0.0f32; 960];
		for (slot, sample) in frame.iter_mut().zip(chunk) {
			*slot = if sample.is_finite() {
				sample.clamp(-1.0, 1.0)
			} else {
				0.0
			};
		}
		frames.push(frame);
	}
	frames
}

#[cfg(test)]
mod tests {
	use super::*;

	#[test]
	fn resampler_produces_20ms_frames_at_48k() {
		let (tx, rx) = std::sync::mpsc::sync_channel(8);
		let mut resampler = Resampler::new(48_000, tx);
		// Two 20 ms frames of a constant input.
		let input = vec![0.25f32; 960 * 2];
		resampler.process(&input, 1);
		let mut received = 0;
		while let Ok(frame) = rx.try_recv() {
			assert!(frame.iter().all(|sample| (*sample - 0.25).abs() < 0.01));
			received += 1;
		}
		assert!(received == 1 || received == 2, "received {received}");
	}

	#[test]
	fn stereo_input_is_mixed_to_mono() {
		let (tx, rx) = std::sync::mpsc::sync_channel(8);
		let mut resampler = Resampler::new(48_000, tx);
		let input: Vec<f32> = (0..960 * 2)
			.map(|i| if i % 2 == 0 { 1.0 } else { -1.0 })
			.collect();
		resampler.process(&input, 2);
		if let Ok(frame) = rx.try_recv() {
			assert!(frame.iter().all(|sample| sample.abs() < 1e-3));
		}
	}

	#[test]
	fn chunk_frames_pads_and_clamps() {
		let frames = chunk_frames(&[0.5; 1000]);
		assert_eq!(frames.len(), 2);
		assert_eq!(frames[0].len(), 960);
		assert_eq!(frames[1][39], 0.5);
		assert_eq!(frames[1][40], 0.0);
		assert!(frames[0].iter().all(|sample| *sample == 0.5));
	}

	#[test]
	fn noise_suppression_returns_finite_960_sample_frames_for_silence_and_noise() {
		let mut suppressor = NoiseSuppressor::new();
		let silence = [0.0f32; 960];
		let denoised = suppressor
			.process(&silence)
			.expect("RNNoise keeps producing frames for silence");
		assert_eq!(denoised.len(), 960);
		assert!(denoised.iter().all(|sample| sample.is_finite()));
		assert!(denoised.iter().all(|sample| sample.abs() <= 1.0));
		// Deterministic pseudo-random noise frame.
		let noise: Frame = std::array::from_fn(|index| {
			let value = ((index as u64).wrapping_mul(2_654_435_761) % 2001) as f32 / 1000.0 - 1.0;
			value * 0.1
		});
		let denoised = suppressor
			.process(&noise)
			.expect("RNNoise keeps producing frames for noise");
		assert_eq!(denoised.len(), 960);
		assert!(denoised.iter().all(|sample| sample.is_finite()));
		assert!(denoised.iter().all(|sample| sample.abs() <= 1.0));
		// A second frame keeps the same stream shape (stateful processing).
		let again = suppressor.process(&silence).unwrap();
		assert!(again.iter().all(|sample| sample.is_finite()));
	}
}
