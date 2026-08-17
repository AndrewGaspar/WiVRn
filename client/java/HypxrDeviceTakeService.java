package org.meumeu.wivrn;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.Rect;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CameraMetadata;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.CaptureResult;
import android.hardware.camera2.TotalCaptureResult;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import java.io.BufferedWriter;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStreamWriter;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Records the headset's own passthrough cameras.
 *
 * It lives in the recorder process, not the immersive one, and it never touches
 * the frame loop: the cameras write into MediaCodec input surfaces, the codecs
 * drain on their own threads, and the only thing that crosses back into the
 * client is a status string. A take that fails takes nothing with it.
 *
 * What it records, and why each part is recorded the way it is, is in
 * {@link HypxrCameraRecord}. What it could not record ends up in that record's
 * notes and in the take's status, because a take that quietly recorded one
 * camera when two were asked for would be discovered months later, in post.
 */
public final class HypxrDeviceTakeService extends Service
{
	static final String ACTION_BEGIN = "org.meumeu.wivrn.HYPXR_TAKE_BEGIN";
	static final String ACTION_END = "org.meumeu.wivrn.HYPXR_TAKE_END";
	static final String EXTRA_STOP_REASON = "stop-reason";
	static final String STATUS_FILE = "take-status.json";

	private static final String TAG = "HypxrTake";
	private static final String CHANNEL = "hypxr-take";
	private static final int NOTIFICATION_ID = 0x4853;

	// A stopped service can be handed another ACTION_BEGIN before Android has
	// destroyed it -- stopSelf() is a request, not an event -- so the per-take
	// state is resettable rather than final. A take that leaves this instance
	// wedged would wedge the whole subsystem for the life of the process.
	private final AtomicBoolean stopping = new AtomicBoolean();
	private volatile HypxrOnce finishGate = new HypxrOnce();
	private volatile boolean finished;
	private final List<CameraStream> streams = new CopyOnWriteArrayList<>();
	// Written by the camera thread, both drain threads and the finish thread,
	// and iterated by the finish thread while the others may still be running.
	private final List<String> notes = new CopyOnWriteArrayList<>();

	// The camera record has one writer at a time and it is not the service
	// monitor: finish() waits on threads that write records, so sharing a lock
	// with them would deadlock every stop.
	private final Object recordLock = new Object();

	private HandlerThread cameraThread;
	private HandlerThread setupThread;
	private Handler cameraHandler;
	private HypxrTakeFiles files;
	private HypxrTakeSettings settings;
	private HypxrClockAnchor anchor = HypxrClockAnchor.NONE;
	private BufferedWriter record;
	/** SENSOR_INFO_TIMESTAMP_SOURCE, as the camera reported it. Never assumed. */
	private String timestampSource = "unavailable";
	private boolean timestampIsBoottime;
	private long startedAtMs;
	private volatile String stopReason = "user";

	@Override
	public IBinder onBind(Intent intent)
	{
		return null;
	}

	@Override
	public int onStartCommand(Intent intent, int flags, int startId)
	{
		if (intent == null)
			return START_NOT_STICKY;
		if (ACTION_END.equals(intent.getAction()))
		{
			requestStop(intent.getStringExtra(EXTRA_STOP_REASON));
			return START_NOT_STICKY;
		}
		if (!ACTION_BEGIN.equals(intent.getAction()) || !HypxrDeviceTakeController.enabled(this))
		{
			stopSelf();
			return START_NOT_STICKY;
		}

		startForeground(NOTIFICATION_ID, notification("Starting take"));

		// Setup runs on the take's own thread, never here. This service lives
		// in the process that holds the immersive session now, and configuring
		// two encoders and opening two cameras is tens of milliseconds of work
		// that has no business on the thread Android dispatches the activity's
		// lifecycle and input on.
		final Intent begin = intent;
		setupThread = new HandlerThread("hypxr-take-setup");
		setupThread.start();
		new Handler(setupThread.getLooper()).post(() -> {
			try
			{
				begin(begin);
			}
			catch (Exception e)
			{
				fail("take setup failed", e);
			}
		});
		return START_NOT_STICKY;
	}

	private void begin(Intent intent) throws IOException
	{
		if (files != null)
		{
			if (!finished)
				throw new IllegalStateException("take already active");
			// The previous take finished but Android has not torn this instance
			// down yet; a new start cancels the pending stopSelf and lands
			// here. Begin again rather than failing a take the host was told
			// had started.
			resetForNewTake();
		}

		HypxrTakeRequest request = HypxrTakeExtras.requestFromIntent(intent);
		anchor = HypxrTakeExtras.anchorFromIntent(intent);
		settings = request.resolve(
			getResources().getInteger(R.integer.hypxr_take_camera_width),
			getResources().getInteger(R.integer.hypxr_take_camera_height));
		for (String clamp: settings.clamps)
			Log.w(TAG, "take request clamped: " + clamp);
		if (!anchor.valid())
			notes.add("no clock anchor: device timestamps cannot be converted to the client's XrTime");

		File directory = HypxrRecordingFiles.directory(this);
		if (directory == null)
			throw new IOException("external Movies directory unavailable");
		String id = intent.getStringExtra(HypxrTakeExtras.EXTRA_TAKE_ID);
		files = id == null || id.isEmpty()
			? new HypxrTakeFiles(directory, new java.util.Date())
			: new HypxrTakeFiles(directory, id);

		cameraThread = new HandlerThread("hypxr-take-camera");
		cameraThread.start();
		cameraHandler = new Handler(cameraThread.getLooper());

		String degraded = intent.getStringExtra(HypxrTakeExtras.EXTRA_TAKE_NOTE);
		if (degraded != null)
			notes.add(degraded);

		if (settings.cameras)
			openCameras();
		else if (degraded == null)
			notes.add("cameras were not requested for this take");

		// The header is written even when no camera opened: it carries the
		// clock anchor and the take's identity, which the microphone track and
		// the offline compositor both need, and a take that produced no header
		// would be a take nobody can place in time.
		writeHeader();

		startedAtMs = SystemClock.elapsedRealtime();
		if (!HypxrDeviceTakeController.STATE.recordingStarted(files.id))
			throw new IllegalStateException("take state changed during setup");
		writeStatus(this, HypxrDeviceTakeController.STATE);
		startForeground(NOTIFICATION_ID, notification(describe()));
		Log.i(TAG, "take started: " + files.id + " " + describe());
	}

	private void resetForNewTake()
	{
		streams.clear();
		notes.clear();
		files = null;
		settings = null;
		anchor = HypxrClockAnchor.NONE;
		record = null;
		timestampSource = "unavailable";
		timestampIsBoottime = false;
		startedAtMs = 0;
		stopReason = "user";
		finishGate = new HypxrOnce();
		finished = false;
		stopping.set(false);
	}

	private String describe()
	{
		StringBuilder out = new StringBuilder();
		out.append(streams.size()).append(" camera(s)");
		for (CameraStream stream: streams)
			out.append(' ').append(stream.eye).append('=').append(stream.width).append('x').append(stream.height);
		if (settings != null && settings.mic)
			out.append(", microphone");
		return out.toString();
	}

	// ---------------------------------------------------------------- cameras

	private void openCameras()
	{
		CameraManager manager = (CameraManager)getSystemService(Context.CAMERA_SERVICE);
		if (manager == null)
		{
			notes.add("no camera service");
			return;
		}

		List<HypxrPassthroughCameras.Candidate> candidates = new ArrayList<>();
		try
		{
			for (String cameraId: manager.getCameraIdList())
			{
				CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
				Integer source = vendorInt(characteristics, HypxrPassthroughCameras.KEY_CAMERA_SOURCE);
				Integer position = vendorInt(characteristics, HypxrPassthroughCameras.KEY_POSITION);
				float[] translation = characteristics.get(CameraCharacteristics.LENS_POSE_TRANSLATION);
				Float poseX = translation != null && translation.length > 0 ? translation[0] : null;
				Log.i(TAG, "camera " + cameraId + " source=" + source + " position=" + position + " poseX=" + poseX);
				// A camera that positively says it is not a passthrough camera
				// is dropped here; one that says nothing is kept, because the
				// vendor tags are exactly what an older or a different OS may
				// decline to publish.
				if (source != null && source != HypxrPassthroughCameras.SOURCE_PASSTHROUGH)
					continue;
				candidates.add(new HypxrPassthroughCameras.Candidate(cameraId, source, position, poseX));
			}
		}
		catch (CameraAccessException | RuntimeException e)
		{
			notes.add("cannot enumerate cameras: " + e);
			Log.e(TAG, "cannot enumerate cameras", e);
			return;
		}

		HypxrPassthroughCameras.Selection selection = HypxrPassthroughCameras.select(candidates);
		notes.addAll(selection.notes);
		if (!selection.any())
		{
			notes.add("no passthrough camera found; Passthrough Camera Access needs Horizon OS v74 or newer, on a Quest 3 or 3S, with passthrough enabled");
			return;
		}

		// One at a time. Meta's own sample README limits an app to a single
		// passthrough camera at once while its docs describe both, and the
		// contradiction is open in their tracker -- so opening the second while
		// the first is still being handed over is exactly how both would be
		// lost. The second open waits for the first camera's fate, whatever it
		// turns out to be, and the trace says which happened.
		openCamera(manager, selection.left, HypxrTakeFiles.LEFT,
			() -> openCamera(manager, selection.right, HypxrTakeFiles.RIGHT, () -> {}));
	}

	private void openCamera(CameraManager manager, HypxrPassthroughCameras.Candidate candidate, String eye, Runnable next)
	{
		if (candidate == null)
		{
			notes.add("no camera for " + eye);
			next.run();
			return;
		}
		try
		{
			CameraStream stream = new CameraStream(eye, candidate, manager);
			streams.add(stream);
			stream.start(manager, next);
		}
		catch (Exception e)
		{
			notes.add("camera " + eye + " (" + candidate.id + ") failed: " + e);
			Log.e(TAG, "cannot start camera " + eye, e);
			next.run();
		}
	}

	/**
	 * Read one of Meta's vendor metadata tags.
	 *
	 * The tag is looked up by name among the keys the characteristics actually
	 * publish, rather than by constructing a Key with a guessed element type.
	 * Meta's own samples disagree about that type -- the Kotlin ones use
	 * Integer, the Unity one reads a one-element byte array -- and this way the
	 * question never has to be answered.
	 */
	private static Integer vendorInt(CameraCharacteristics characteristics, String name)
	{
		try
		{
			for (CameraCharacteristics.Key<?> key: characteristics.getKeys())
			{
				if (!name.equals(key.getName()))
					continue;
				Object value = characteristics.get(key);
				if (value instanceof Number)
					return ((Number)value).intValue();
				if (value instanceof byte[] && ((byte[])value).length > 0)
					return (int)((byte[])value)[0];
				if (value instanceof int[] && ((int[])value).length > 0)
					return ((int[])value)[0];
				return null;
			}
		}
		catch (RuntimeException e)
		{
			Log.w(TAG, "cannot read " + name, e);
		}
		return null;
	}

	private final class CameraStream
	{
		final String eye;
		final String cameraId;
		final HypxrCameraCalibration calibration;
		final int width;
		final int height;
		final int frameRate;

		private final MediaCodec codec;
		private final MediaMuxer muxer;
		private final Surface inputSurface;
		private final File partial;
		private final File completed;
		private final Thread drainThread;
		private final AtomicBoolean drained = new AtomicBoolean();

		/** Which sensor frame each encoded frame is. */
		final HypxrFramePairing pairing;
		/** Whether onOpened ever fired, which is what onDisconnected alone cannot say. */
		private volatile boolean opened;

		private volatile CameraDevice device;
		private volatile CameraCaptureSession session;
		private volatile boolean muxerStarted;
		private volatile int trackIndex = -1;
		private volatile long encodedSamples;

		CameraStream(String eye, HypxrPassthroughCameras.Candidate candidate, CameraManager manager) throws Exception
		{
			this.eye = eye;
			this.cameraId = candidate.id;
			this.calibration = new HypxrCameraCalibration(eye, candidate.id);
			calibration.cameraSource = candidate.cameraSource == null ? null : String.valueOf(candidate.cameraSource);
			calibration.position = candidate.position == null ? null : String.valueOf(candidate.position);

			CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
			readCalibration(characteristics);

			List<int[]> offered = encoderSizes(characteristics);
			StringBuilder offeredText = new StringBuilder();
			for (int[] offeredSize: offered)
			{
				if (offeredText.length() > 0)
					offeredText.append(' ');
				offeredText.append(offeredSize[0]).append('x').append(offeredSize[1]);
			}
			calibration.offeredSizes = offeredText.toString();
			int[] size = HypxrPassthroughCameras.chooseSize(offered, settings.cameraWidthPx, settings.cameraHeightPx, calibration.notes);
			calibration.requestedWidth = settings.cameraWidthPx;
			calibration.requestedHeight = settings.cameraHeightPx;
			calibration.effectiveWidth = size[0];
			calibration.effectiveHeight = size[1];
			this.width = size[0];
			this.height = size[1];
			this.frameRate = getResources().getInteger(R.integer.hypxr_take_camera_frame_rate);
			this.pairing = new HypxrFramePairing(frameRate);

			files.prepareCameraDirectory();
			partial = files.cameraVideoPartial(eye);
			completed = files.cameraVideo(eye);

			// Built into locals first. A codec that is created and then
			// abandoned holds a hardware encoder session, and there are only so
			// many: the second camera of this take, or the next take
			// altogether, would be the one that pays for it. Every step from
			// configure() to start() can throw on a size or a format this
			// encoder will not take.
			MediaCodec newCodec = null;
			Surface newSurface = null;
			MediaMuxer newMuxer = null;
			try
			{
				newCodec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
				MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
				format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
				format.setInteger(MediaFormat.KEY_BIT_RATE, getResources().getInteger(R.integer.hypxr_take_camera_bit_rate));
				format.setInteger(MediaFormat.KEY_FRAME_RATE, frameRate);
				format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
				newCodec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
				newSurface = newCodec.createInputSurface();
				newMuxer = new MediaMuxer(partial.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
				newCodec.start();
			}
			catch (Exception e)
			{
				releaseEncoder(newCodec, newSurface, newMuxer);
				throw e;
			}

			codec = newCodec;
			inputSurface = newSurface;
			muxer = newMuxer;

			drainThread = new Thread(this::drain, "hypxr-take-drain-" + eye);
			drainThread.start();
		}

		private void readCalibration(CameraCharacteristics characteristics)
		{
			calibration.intrinsics = characteristics.get(CameraCharacteristics.LENS_INTRINSIC_CALIBRATION);
			calibration.poseTranslation = characteristics.get(CameraCharacteristics.LENS_POSE_TRANSLATION);
			calibration.poseRotation = characteristics.get(CameraCharacteristics.LENS_POSE_ROTATION);

			Integer reference = characteristics.get(CameraCharacteristics.LENS_POSE_REFERENCE);
			calibration.poseReference = reference == null ? null : poseReferenceName(reference);

			// LENS_DISTORTION is the model Android documents as Brown-Conrady
			// and supersedes the differently normalised LENS_RADIAL_DISTORTION.
			// Neither of Meta's samples reads either one, so whether a Quest
			// publishes them is a question this take answers rather than
			// assumes: whatever is there is recorded, and null is recorded as
			// null.
			float[] distortion = characteristics.get(CameraCharacteristics.LENS_DISTORTION);
			if (distortion != null)
			{
				calibration.distortion = distortion;
				calibration.distortionModel = "brown_conrady_lens_distortion";
			}
			else
			{
				float[] radial = characteristics.get(CameraCharacteristics.LENS_RADIAL_DISTORTION);
				if (radial != null)
				{
					calibration.distortion = radial;
					calibration.distortionModel = "deprecated_lens_radial_distortion";
				}
				else
					calibration.notes.add("camera published no distortion coefficients");
			}

			calibration.preCorrectionActiveArray = rect(characteristics.get(
				CameraCharacteristics.SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE));
			calibration.activeArray = rect(characteristics.get(CameraCharacteristics.SENSOR_INFO_ACTIVE_ARRAY_SIZE));
			Integer orientation = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
			if (orientation != null)
				calibration.sensorOrientation = orientation;

			if (calibration.intrinsics == null)
				calibration.notes.add("camera published no LENS_INTRINSIC_CALIBRATION");
			if (calibration.poseTranslation == null || calibration.poseRotation == null)
				calibration.notes.add("camera published no lens pose");

			Integer source = characteristics.get(CameraCharacteristics.SENSOR_INFO_TIMESTAMP_SOURCE);
			if (source != null && source == CameraMetadata.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME)
				timestampIsBoottime = true;
			timestampSource = source == null
				? "unavailable"
				: (source == CameraMetadata.SENSOR_INFO_TIMESTAMP_SOURCE_REALTIME ? "REALTIME" : "UNKNOWN");
		}

		private List<int[]> encoderSizes(CameraCharacteristics characteristics)
		{
			StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
			List<int[]> sizes = new ArrayList<>();
			if (map == null)
				return sizes;
			Size[] offered = map.getOutputSizes(MediaCodec.class);
			if (offered == null)
				return sizes;
			for (Size size: offered)
				sizes.add(new int[]{size.getWidth(), size.getHeight()});
			return sizes;
		}

		/**
		 * Open this camera, and run {@code next} once its fate is known either
		 * way.
		 *
		 * The trace matters as much as the outcome. Android documents that
		 * {@code onDisconnected} may be called <em>instead of</em>
		 * {@code onOpened} when the open itself fails -- so "disconnected" on
		 * its own does not say whether the camera was ever handed over. The
		 * first attended run could not tell those apart, and they are different
		 * bug classes. Every transition is now recorded in order.
		 */
		void start(CameraManager manager, Runnable next) throws CameraAccessException
		{
			final HypxrOnce proceed = new HypxrOnce();
			manager.openCamera(cameraId, new CameraDevice.StateCallback()
			{
				@Override
				public void onOpened(CameraDevice camera)
				{
					opened = true;
					calibration.notes.add("state: onOpened");
					device = camera;
					configure(camera);
					if (proceed.enter())
						next.run();
				}

				@Override
				public void onDisconnected(CameraDevice camera)
				{
					Log.w(TAG, "camera " + eye + " disconnected (opened=" + opened + ")");
					calibration.notes.add(opened
						? "state: onDisconnected after onOpened -- the camera was handed over and then taken away"
						: "state: onDisconnected without onOpened -- the open itself failed; the camera was never handed over");
					camera.close();
					device = null;
					if (proceed.enter())
						next.run();
				}

				@Override
				public void onError(CameraDevice camera, int error)
				{
					Log.e(TAG, "camera " + eye + " error " + error);
					calibration.notes.add("state: onError " + error + " (" + errorName(error) + ", opened=" + opened + ")");
					camera.close();
					device = null;
					if (proceed.enter())
						next.run();
				}
			}, cameraHandler);
		}

		@SuppressWarnings("deprecation")
		private void configure(CameraDevice camera)
		{
			try
			{
				camera.createCaptureSession(Collections.singletonList(inputSurface), new CameraCaptureSession.StateCallback()
				{
					@Override
					public void onConfigured(CameraCaptureSession configured)
					{
						// Recorded because its absence was misread once: no
						// onConfigureFailed proves nothing if the session was
						// never attempted.
						calibration.notes.add("state: onConfigured (MediaCodec input surface accepted at " +
							width + "x" + height + ")");
						session = configured;
						repeat(camera, configured);
					}

					@Override
					public void onConfigureFailed(CameraCaptureSession configured)
					{
						// The one thing Meta does not document: whether a
						// MediaCodec input surface is an acceptable Camera2
						// output on Horizon OS. If it is not, this is where it
						// shows, and the take says so instead of producing an
						// empty video nobody can explain.
						Log.e(TAG, "camera " + eye + " would not configure a MediaCodec input surface");
						calibration.notes.add("the camera refused a MediaCodec input surface at " + width + "x" + height +
							"; an ImageReader path would be needed on this OS");
					}
				}, cameraHandler);
			}
			catch (CameraAccessException | RuntimeException e)
			{
				Log.e(TAG, "cannot create a capture session for " + eye, e);
				calibration.notes.add("capture session failed: " + e);
			}
		}

		private void repeat(CameraDevice camera, CameraCaptureSession configured)
		{
			try
			{
				CaptureRequest.Builder builder = request(camera);
				builder.addTarget(inputSurface);
				Range<Integer> range = frameRateRange(camera);
				if (range != null)
					builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, range);
				configured.setRepeatingRequest(builder.build(), captureCallback, cameraHandler);
			}
			catch (CameraAccessException | RuntimeException e)
			{
				Log.e(TAG, "cannot start the repeating request for " + eye, e);
				calibration.notes.add("repeating request failed: " + e);
			}
		}

		private CaptureRequest.Builder request(CameraDevice camera) throws CameraAccessException
		{
			try
			{
				return camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
			}
			catch (IllegalArgumentException e)
			{
				calibration.notes.add("TEMPLATE_RECORD unavailable; using TEMPLATE_PREVIEW");
				return camera.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
			}
		}

		private Range<Integer> frameRateRange(CameraDevice camera)
		{
			try
			{
				CameraManager manager = (CameraManager)getSystemService(Context.CAMERA_SERVICE);
				Range<Integer>[] ranges = manager.getCameraCharacteristics(cameraId)
					.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
				if (ranges == null)
					return null;
				Range<Integer> best = null;
				for (Range<Integer> range: ranges)
				{
					if (range.getUpper() > frameRate)
						continue;
					if (best == null || range.getUpper() > best.getUpper())
						best = range;
				}
				if (best == null)
					calibration.notes.add("camera offers no frame-rate range at or below " + frameRate +
						" fps; using its default (" + Arrays.toString(ranges) + ")");
				else
					calibration.notes.add("frame-rate range " + best);
				return best;
			}
			catch (CameraAccessException | RuntimeException e)
			{
				return null;
			}
		}

		private final CameraCaptureSession.CaptureCallback captureCallback = new CameraCaptureSession.CaptureCallback()
		{
			@Override
			public void onCaptureCompleted(CameraCaptureSession captureSession, CaptureRequest request, TotalCaptureResult result)
			{
				Long timestamp = result.get(CaptureResult.SENSOR_TIMESTAMP);
				if (timestamp == null)
					return;
				Long exposure = result.get(CaptureResult.SENSOR_EXPOSURE_TIME);
				// Readout time is a capture *result*, not a characteristic, so
				// it can only be had from a frame. Taken once: v1 does nothing
				// with it, and rolling-shutter correction is impossible later
				// without it.
				if (calibration.rollingShutterSkewNs < 0)
				{
					Long skew = result.get(CaptureResult.SENSOR_ROLLING_SHUTTER_SKEW);
					if (skew != null)
						calibration.rollingShutterSkewNs = skew;
				}
				// The record is written when the frame comes out of the
				// encoder, not when it went in: a capture whose buffer the
				// encoder never consumed has no video frame to be the n-th of.
				appendFrames(eye, pairing.capture(timestamp, exposure == null ? -1 : exposure));
			}
		};

		private void drain()
		{
			MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
			long deadlineMs = Long.MAX_VALUE;
			try
			{
				while (true)
				{
					// The escape hatch is a deadline, not the first idle poll:
					// an encoder that was given input still has frames to emit
					// after end-of-stream is signalled, and leaving before it
					// says so truncates the video by however much was in
					// flight. A codec that never got input never emits
					// end-of-stream at all, which is what the deadline is for.
					if (drained.get() && deadlineMs == Long.MAX_VALUE)
						deadlineMs = SystemClock.elapsedRealtime() + 4000;
					int index = codec.dequeueOutputBuffer(info, 10_000);
					if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED)
					{
						trackIndex = muxer.addTrack(codec.getOutputFormat());
						muxer.start();
						muxerStarted = true;
					}
					else if (index >= 0)
					{
						ByteBuffer output = codec.getOutputBuffer(index);
						if (output != null && muxerStarted && info.size > 0 &&
						    (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0)
						{
							output.position(info.offset);
							output.limit(info.offset + info.size);
							muxer.writeSampleData(trackIndex, output, info);
							++encodedSamples;
							// One record per frame that is really in the file,
							// written here so that the n-th undropped record is
							// the n-th frame of it by construction.
							appendFrames(eye, pairing.encoded(info.presentationTimeUs));
						}
						codec.releaseOutputBuffer(index, false);
						if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0)
							break;
					}
					else if (SystemClock.elapsedRealtime() > deadlineMs)
					{
						calibration.notes.add("encoder did not finish within 4 seconds of end-of-stream");
						break;
					}
				}
			}
			catch (Exception e)
			{
				Log.w(TAG, "camera " + eye + " drain ended: " + e);
				calibration.notes.add("encoder drain ended: " + e);
			}
		}

		/** Stops the camera, ends the stream, and renames the video into place. */
		void close()
		{
			try
			{
				if (session != null)
				{
					session.stopRepeating();
					session.close();
				}
			}
			catch (CameraAccessException | RuntimeException e)
			{
				Log.w(TAG, "camera " + eye + " session close failed", e);
			}
			session = null;

			try
			{
				if (device != null)
					device.close();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "camera " + eye + " close failed", e);
			}
			device = null;

			try
			{
				codec.signalEndOfInputStream();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "camera " + eye + " end of stream failed", e);
			}
			drained.set(true);

			try
			{
				drainThread.join(5000);
			}
			catch (InterruptedException e)
			{
				Thread.currentThread().interrupt();
			}

			closeQuietly();

			if (encodedSamples > 0)
			{
				try
				{
					HypxrTakeFiles.finalizeFile(partial, completed);
				}
				catch (IOException e)
				{
					Log.e(TAG, "cannot finalize " + partial, e);
					calibration.notes.add("cannot finalize the video: " + e);
				}
			}
			else
				calibration.notes.add("encoder produced no samples; the video was left as a .partial");

		}

		/**
		 * Whatever is still queued was captured and never encoded. Called after
		 * the camera thread is gone, so that nothing can add a frame behind
		 * these and break the order the records are read in.
		 */
		void flush()
		{
			appendFrames(eye, pairing.finish());
			calibration.notes.add(pairing.captures() + " frames captured, " + pairing.frames() + " encoded, " +
				pairing.dropped() + " dropped before the encoder, " + pairing.unmatched() + " without a capture result");
		}

		private void closeQuietly()
		{
			try
			{
				codec.stop();
			}
			catch (Exception e)
			{
				Log.w(TAG, "codec stop failed for " + eye, e);
			}
			try
			{
				codec.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "codec release failed for " + eye, e);
			}
			try
			{
				inputSurface.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "surface release failed for " + eye, e);
			}
			try
			{
				if (muxerStarted)
					muxer.stop();
			}
			catch (Exception e)
			{
				Log.w(TAG, "muxer stop failed for " + eye, e);
			}
			try
			{
				muxer.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "muxer release failed for " + eye, e);
			}
		}
	}

	private static void releaseEncoder(MediaCodec codec, Surface surface, MediaMuxer muxer)
	{
		if (codec != null)
		{
			try
			{
				codec.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "codec release failed during setup", e);
			}
		}
		if (surface != null)
		{
			try
			{
				surface.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "surface release failed during setup", e);
			}
		}
		if (muxer != null)
		{
			try
			{
				muxer.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "muxer release failed during setup", e);
			}
		}
	}


	private static int[] rect(Rect value)
	{
		return value == null ? null : new int[]{value.left, value.top, value.right, value.bottom};
	}

	private static String errorName(int error)
	{
		switch (error)
		{
			case CameraDevice.StateCallback.ERROR_CAMERA_IN_USE: return "ERROR_CAMERA_IN_USE";
			case CameraDevice.StateCallback.ERROR_MAX_CAMERAS_IN_USE: return "ERROR_MAX_CAMERAS_IN_USE";
			case CameraDevice.StateCallback.ERROR_CAMERA_DISABLED: return "ERROR_CAMERA_DISABLED";
			case CameraDevice.StateCallback.ERROR_CAMERA_DEVICE: return "ERROR_CAMERA_DEVICE";
			case CameraDevice.StateCallback.ERROR_CAMERA_SERVICE: return "ERROR_CAMERA_SERVICE";
			default: return "unknown";
		}
	}

	private static String poseReferenceName(int reference)
	{
		switch (reference)
		{
			case CameraMetadata.LENS_POSE_REFERENCE_PRIMARY_CAMERA: return "PRIMARY_CAMERA";
			case CameraMetadata.LENS_POSE_REFERENCE_GYROSCOPE: return "GYROSCOPE";
			case CameraMetadata.LENS_POSE_REFERENCE_UNDEFINED: return "UNDEFINED";
			default: return String.valueOf(reference);
		}
	}

	// ----------------------------------------------------------------- record

	private void writeHeader() throws IOException
	{
		record = new BufferedWriter(new OutputStreamWriter(
			new FileOutputStream(files.cameraRecordPartial), StandardCharsets.UTF_8));
		HypxrCameraCalibration left = calibrationFor(HypxrTakeFiles.LEFT);
		HypxrCameraCalibration right = calibrationFor(HypxrTakeFiles.RIGHT);
		record.write(HypxrCameraRecord.header(
			files.id,
			settings,
			left,
			right,
			timestampSource,
			timestampIsBoottime,
			anchor,
			getResources().getInteger(R.integer.hypxr_take_camera_frame_rate),
			MediaFormat.MIMETYPE_VIDEO_AVC,
			getResources().getInteger(R.integer.hypxr_take_camera_bit_rate),
			Build.VERSION.RELEASE + " (" + Build.DISPLAY + ", sdk " + Build.VERSION.SDK_INT + ")",
			horizonOsVersion(),
			captureProcess(),
			ptsOffsetNs(),
			frameCounts(),
			notes));
		record.flush();
	}

	/**
	 * The measured difference between a frame's container timestamp and its
	 * sensor timestamp, or null before any frame has been paired.
	 *
	 * It is a measurement rather than a constant on purpose: Android rebases
	 * the timebase of buffers that go from a REALTIME camera straight into an
	 * encoder, and nobody has published whether a Quest's passthrough camera is
	 * one. A take that recorded the number can be read correctly either way.
	 */
	private Long ptsOffsetNs()
	{
		for (CameraStream stream: streams)
		{
			Long offset = stream.pairing.offsetNs();
			if (offset != null)
				return offset;
		}
		return null;
	}

	/**
	 * Which process opened the cameras.
	 *
	 * The first attended run failed because this was the recorder's helper
	 * process, which holds no immersive session; a take that records the answer
	 * makes that diagnosis a fact in the file rather than a deduction from a
	 * log nobody kept.
	 */
	private String captureProcess()
	{
		try
		{
			return getApplicationInfo().processName + " (pid " + android.os.Process.myPid() + ")";
		}
		catch (RuntimeException e)
		{
			return null;
		}
	}

	/** Per camera: captured, encoded, dropped before the encoder, unmatched. */
	private String frameCounts()
	{
		if (streams.isEmpty())
			return null;
		StringBuilder out = new StringBuilder();
		out.append('{');
		for (int i = 0; i < streams.size(); i++)
		{
			CameraStream stream = streams.get(i);
			if (i > 0)
				out.append(',');
			out.append(HypxrJson.string(stream.eye)).append(":{")
				.append("\"captured\":").append(stream.pairing.captures())
				.append(",\"encoded\":").append(stream.pairing.frames())
				.append(",\"dropped\":").append(stream.pairing.dropped())
				.append(",\"unmatched\":").append(stream.pairing.unmatched())
				.append('}');
		}
		return out.append('}').toString();
	}

	private HypxrCameraCalibration calibrationFor(String eye)
	{
		for (CameraStream stream: streams)
		{
			if (stream.eye.equals(eye))
				return stream.calibration;
		}
		return null;
	}

	/**
	 * Horizon's own version string, which is the number anybody comparing this
	 * take against Meta's release notes needs. It is a system property with no
	 * public API, so it is read reflectively and its absence is not an error.
	 */
	private static String horizonOsVersion()
	{
		try
		{
			Class<?> properties = Class.forName("android.os.SystemProperties");
			Object value = properties.getMethod("get", String.class).invoke(null, "ro.vros.build.version");
			if (value instanceof String && !((String)value).isEmpty())
				return (String)value;
		}
		catch (Exception e)
		{
			Log.i(TAG, "cannot read ro.vros.build.version: " + e);
		}
		return null;
	}

	/**
	 * Append records for one camera.
	 *
	 * Synchronized because three threads reach it -- the camera callback thread
	 * both cameras share, and each camera's drain thread -- and one interleaved
	 * write would corrupt a line and with it the whole ordinal rule.
	 */
	private void appendFrames(String eye, List<HypxrFramePairing.Record> records)
	{
		if (records.isEmpty())
			return;
		synchronized (recordLock)
		{
			appendLocked(eye, records);
		}
	}

	private void appendLocked(String eye, List<HypxrFramePairing.Record> records)
	{
		BufferedWriter writer = record;
		if (writer == null)
			return;
		try
		{
			for (HypxrFramePairing.Record entry: records)
				writer.write(HypxrCameraRecord.frame(eye, entry,
					anchor.toXrTimeNs(entry.deviceNs, timestampIsBoottime)));
			// Flushed per frame on purpose. A take that is killed -- by a
			// thermal shutdown, by the wearer quitting -- keeps every frame it
			// wrote, and the cost is one small write per camera frame against a
			// device that is simultaneously writing two video streams.
			writer.flush();
		}
		catch (IOException e)
		{
			Log.e(TAG, "cannot append to the camera record", e);
			record = null;
		}
	}

	// --------------------------------------------------------------- lifecycle

	private void requestStop(String reason)
	{
		if (reason != null)
			stopReason = reason;
		HypxrDeviceTakeController.STATE.requestStop(stopReason);
		if (!stopping.compareAndSet(false, true))
			return;

		// Not on the caller's thread. Finishing closes two cameras, ends two
		// encoder streams and joins their drain threads with a five-second
		// deadline each, and the caller here is the service's main thread --
		// which is the thread Android watches for a service ANR.
		new Thread(() -> finish(null), "hypxr-take-finish").start();
	}

	private void finish(Exception failure)
	{
		if (!finishGate.enter())
			return;
		stopping.set(true);
		long elapsedMs = startedAtMs == 0 ? 0 : SystemClock.elapsedRealtime() - startedAtMs;

		for (CameraStream stream: streams)
		{
			try
			{
				stream.close();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "camera " + stream.eye + " close failed", e);
				if (failure == null)
					failure = e;
			}
		}

		// Before the record is closed, not after: a capture callback that was
		// already queued when the session stopped is the last writer, and it
		// should find an open file rather than race the close.
		if (cameraThread != null)
		{
			cameraThread.quitSafely();
			try
			{
				cameraThread.join(2000);
			}
			catch (InterruptedException e)
			{
				Thread.currentThread().interrupt();
			}
			cameraThread = null;
			cameraHandler = null;
		}

		if (setupThread != null)
		{
			setupThread.quitSafely();
			setupThread = null;
		}

		for (CameraStream stream: streams)
			stream.flush();

		// The header is rewritten now that the notes are complete: a note that
		// only exists after the take -- a camera that dropped out, an encoder
		// that produced nothing -- is exactly the note that matters, and the
		// header is where a reader looks for it.
		closeRecord();
		try
		{
			rewriteRecord();
		}
		catch (IOException e)
		{
			Log.e(TAG, "cannot finalize the camera record", e);
			if (failure == null)
				failure = e;
		}

		String detail = failure == null
			? "stopped: " + stopReason + "; " + describe() + " in " + elapsedMs + " ms"
			: "failed: " + failure;
		if (failure == null)
			HypxrDeviceTakeController.STATE.stopped(detail, files == null ? null : files.id);
		else
			HypxrDeviceTakeController.STATE.failed(detail, files == null ? null : files.id);
		writeStatus(this, HypxrDeviceTakeController.STATE);
		Log.i(TAG, detail);
		finished = true;
		stopForeground(true);
		stopSelf();
	}

	private void closeRecord()
	{
		synchronized (recordLock)
		{
			closeRecordLocked();
		}
	}

	private void closeRecordLocked()
	{
		BufferedWriter writer = record;
		record = null;
		if (writer == null)
			return;
		try
		{
			writer.close();
		}
		catch (IOException e)
		{
			Log.w(TAG, "cannot close the camera record", e);
		}
	}

	/**
	 * Replace the first line with a header that knows how the take went, then
	 * rename the record into place.
	 */
	private void rewriteRecord() throws IOException
	{
		if (files == null || !files.cameraRecordPartial.isFile())
			return;

		// Streamed rather than loaded: a ten-minute take at two cameras is tens
		// of thousands of lines, and the recorder process has no business
		// holding all of them at once.
		File rewritten = new File(files.directory, files.id + "-cameras.jsonl.rewrite");
		try (java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.InputStreamReader(
			     new java.io.FileInputStream(files.cameraRecordPartial), StandardCharsets.UTF_8));
		     BufferedWriter writer = new BufferedWriter(new OutputStreamWriter(
			     new FileOutputStream(rewritten), StandardCharsets.UTF_8)))
		{
			writer.write(HypxrCameraRecord.header(
				files.id,
				settings,
				calibrationFor(HypxrTakeFiles.LEFT),
				calibrationFor(HypxrTakeFiles.RIGHT),
				timestampSource,
				timestampIsBoottime,
				anchor,
				getResources().getInteger(R.integer.hypxr_take_camera_frame_rate),
				MediaFormat.MIMETYPE_VIDEO_AVC,
				getResources().getInteger(R.integer.hypxr_take_camera_bit_rate),
				Build.VERSION.RELEASE + " (" + Build.DISPLAY + ", sdk " + Build.VERSION.SDK_INT + ")",
				horizonOsVersion(),
				captureProcess(),
				ptsOffsetNs(),
				frameCounts(),
				notes));
			// Drop the header the take started with; everything after it is a
			// frame and is copied through untouched.
			reader.readLine();
			String line;
			while ((line = reader.readLine()) != null)
			{
				writer.write(line);
				writer.write("\n");
			}
		}

		if (!files.cameraRecordPartial.delete())
			Log.w(TAG, "cannot remove " + files.cameraRecordPartial);
		HypxrTakeFiles.finalizeFile(rewritten, files.cameraRecord);
	}

	private void fail(String message, Exception error)
	{
		if (error == null)
			Log.e(TAG, message);
		else
			Log.e(TAG, message, error);
		stopping.set(true);
		final Exception failure = error == null ? new IOException(message) : error;
		// Off the main thread for the same reason a stop is: finishing can wait
		// on encoder threads, and this is the thread Android watches.
		new Thread(() -> finish(failure), "hypxr-take-fail").start();
	}

	@Override
	public void onDestroy()
	{
		requestStop("service-destroyed");
		super.onDestroy();
	}

	private Notification notification(String text)
	{
		NotificationManager manager = (NotificationManager)getSystemService(Context.NOTIFICATION_SERVICE);
		manager.createNotificationChannel(new NotificationChannel(CHANNEL, "HypXR device take", NotificationManager.IMPORTANCE_LOW));
		Intent stop = new Intent(this, HypxrDeviceTakeService.class).setAction(ACTION_END).putExtra(EXTRA_STOP_REASON, "notification");
		PendingIntent pendingStop = PendingIntent.getService(this, 0, stop, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
		return new Notification.Builder(this, CHANNEL)
			.setSmallIcon(R.mipmap.ic_wivrn_launcher)
			.setContentTitle("HypXR device take")
			.setContentText(text)
			.setOngoing(true)
			.addAction(new Notification.Action.Builder(null, "Stop", pendingStop).build())
			.build();
	}

	static void writeStatus(Context context, HypxrRecorderStateMachine state)
	{
		File directory = HypxrRecordingFiles.directory(context);
		if (directory == null)
			return;
		if (!directory.isDirectory() && !directory.mkdirs())
			return;
		HypxrRecorderStateMachine.Snapshot snapshot = state.snapshot();
		String json = "{\n  \"state\": " + HypxrJson.string(snapshot.state.name().toLowerCase(Locale.ROOT)) +
			",\n  \"result\": " + HypxrJson.string(snapshot.result.name().toLowerCase(Locale.ROOT)) +
			",\n  \"detail\": " + HypxrJson.string(snapshot.detail) +
			",\n  \"take\": " + HypxrJson.string(snapshot.output) + "\n}\n";
		File file = new File(directory, STATUS_FILE);
		File temporary = new File(directory, STATUS_FILE + ".tmp");
		try (FileOutputStream stream = new FileOutputStream(temporary))
		{
			stream.write(json.getBytes(StandardCharsets.UTF_8));
			stream.getFD().sync();
		}
		catch (IOException e)
		{
			Log.e(TAG, "cannot write " + file, e);
			return;
		}
		if (!temporary.renameTo(file))
			Log.e(TAG, "cannot replace " + file);
	}
}
