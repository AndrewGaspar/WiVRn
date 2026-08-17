package org.meumeu.wivrn;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.Display;
import android.view.Surface;
import android.view.WindowManager;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Date;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;

public final class HypxrRecorderService extends Service
{
	static final String ACTION_BEGIN = "org.meumeu.wivrn.HYPXR_RECORD_SERVICE_BEGIN";
	static final String ACTION_END = "org.meumeu.wivrn.HYPXR_RECORD_SERVICE_END";
	static final String EXTRA_RESULT_CODE = "result-code";
	static final String EXTRA_RESULT_DATA = "result-data";
	static final String EXTRA_STOP_REASON = "stop-reason";
	private static final String TAG = "HypxrRecorder";
	private static final String CHANNEL = "hypxr-recorder";
	private static final int NOTIFICATION_ID = 0x4852;
	private static final long WATCHDOG_INTERVAL_MS = 1000;
	private static final long WATCHDOG_TIMEOUT_MS = 8000;

	private final AtomicBoolean stopping = new AtomicBoolean();
	private final HypxrOnce finishGate = new HypxrOnce();
	private final Handler watchdogHandler = new Handler(Looper.getMainLooper());
	private final HypxrRecorderProgress progress = new HypxrRecorderProgress();
	// The forensic record of this recording. It exists from the first moment
	// the service does, so a capture that dies during setup still writes one.
	private final HypxrRecorderSidecar sidecar = new HypxrRecorderSidecar();
	private MediaProjection projection;
	private MediaProjection.Callback projectionCallback;
	private HypxrCallbackRegistration callbackRegistration;
	private VirtualDisplay display;
	private VirtualDisplay.Callback displayCallback;
	private MediaCodec codec;
	private MediaMuxer muxer;
	private Surface inputSurface;
	private Thread drainThread;
	private HypxrRecordingFiles files;
	private boolean muxerStarted;
	private int trackIndex = -1;
	private long startedAtMs;
	private volatile String stopReason = "user";
	private final Runnable progressWatchdog = new Runnable()
	{
		@Override
		public void run()
		{
			if (stopping.get())
				return;
			long nowMs = SystemClock.elapsedRealtime();
			if (progress.stalled(nowMs, WATCHDOG_TIMEOUT_MS))
			{
				sidecar.watchdogTriggered = true;
				Log.e(TAG, "capture made no encoded-frame progress for " + WATCHDOG_TIMEOUT_MS + "ms; stopping");
				requestStop("watchdog-no-encoded-frame-progress");
				return;
			}
			watchdogHandler.postDelayed(this, WATCHDOG_INTERVAL_MS);
		}
	};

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
		if (!ACTION_BEGIN.equals(intent.getAction()) || !HypxrRecorderController.enabled(this))
		{
			stopSelf();
			return START_NOT_STICKY;
		}

		startForeground(NOTIFICATION_ID, notification("Starting capture"));
		Intent resultData = getResultData(intent);
		if (resultData == null)
		{
			fail("missing one-time MediaProjection consent token", null);
			return START_NOT_STICKY;
		}
		try
		{
			begin(intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED), resultData,
				HypxrCaptureExtras.fromIntent(intent));
		}
		catch (Exception e)
		{
			fail("capture setup failed", e);
		}
		return START_NOT_STICKY;
	}

	@SuppressWarnings("deprecation")
	private static Intent getResultData(Intent intent)
	{
		if (Build.VERSION.SDK_INT >= 33)
			return intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent.class);
		return intent.getParcelableExtra(EXTRA_RESULT_DATA);
	}

	private void begin(int resultCode, Intent resultData, HypxrCaptureRequest requested) throws IOException
	{
		if (projection != null)
			throw new IllegalStateException("capture already active");

		// Read the capture source now, not once per process: Meta's capture
		// properties reshape the surface between recordings, and a cached size
		// from process start would describe the wrong recording.
		readCaptureSource();

		HypxrCaptureSettings settings = requested.resolve(
			getResources().getInteger(R.integer.hypxr_recorder_max_width),
			getResources().getInteger(R.integer.hypxr_recorder_frame_rate),
			getResources().getInteger(R.integer.hypxr_recorder_bit_rate));
		sidecar.settings = settings;
		if (settings.fromControl())
			Log.i(TAG, "host asked for capture " + requested + "; using " + settings);
		for (String clamp: settings.clamps)
			Log.w(TAG, "capture request clamped: " + clamp);
		if (settings.frameRate <= 0 || settings.bitRateBps <= 0)
			throw new IOException("invalid capture rate " + settings.frameRate + "fps/" + settings.bitRateBps + "bps");

		File directory = HypxrRecordingFiles.directory(this);
		if (directory == null)
			throw new IOException("external Movies directory unavailable");
		files = new HypxrRecordingFiles(directory, new Date());

		MediaProjectionManager manager = (MediaProjectionManager)getSystemService(Context.MEDIA_PROJECTION_SERVICE);
		projection = manager.getMediaProjection(resultCode, resultData);
		if (projection == null)
			throw new IOException("system rejected MediaProjection token");
		projectionCallback = new MediaProjection.Callback()
		{
			@Override
			public void onStop()
			{
				requestStop("projection-revoked");
			}
		};
		projection.registerCallback(projectionCallback, new Handler(Looper.getMainLooper()));
		MediaProjection registeredProjection = projection;
		MediaProjection.Callback registeredCallback = projectionCallback;
		callbackRegistration = new HypxrCallbackRegistration(() -> registeredProjection.unregisterCallback(registeredCallback));

		codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
		HypxrCaptureGeometry geometry = fitToEncoder(codec, settings.maxWidthPx);
		sidecar.width = geometry.width;
		sidecar.height = geometry.height;

		MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, geometry.width, geometry.height);
		format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
		format.setInteger(MediaFormat.KEY_BIT_RATE, settings.bitRateBps);
		format.setInteger(MediaFormat.KEY_FRAME_RATE, settings.frameRate);
		format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
		codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
		inputSurface = codec.createInputSurface();
		muxer = new MediaMuxer(files.partial.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
		codec.start();

		displayCallback = new VirtualDisplay.Callback()
		{
			@Override
			public void onPaused()
			{
				sidecar.virtualDisplayPauses++;
				Log.w(TAG, "capture virtual display paused");
			}

			@Override
			public void onResumed()
			{
				sidecar.virtualDisplayResumes++;
				Log.i(TAG, "capture virtual display resumed");
			}

			@Override
			public void onStopped()
			{
				Log.w(TAG, "capture virtual display stopped");
			}
		};
		display = projection.createVirtualDisplay("HypXR Recorder", geometry.width, geometry.height, sidecar.densityDpi,
			DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR, inputSurface, displayCallback, watchdogHandler);
		if (display == null)
			throw new IOException("MediaProjection did not create a virtual display");
		sidecar.virtualDisplayWidth = geometry.width;
		sidecar.virtualDisplayHeight = geometry.height;

		startedAtMs = SystemClock.elapsedRealtime();
		progress.start(startedAtMs);
		if (!HypxrRecorderController.STATE.recordingStarted(files.partial.getAbsolutePath()))
			throw new IllegalStateException("recorder state changed during setup");
		writeStatus(this, HypxrRecorderController.STATE, files);
		startForeground(NOTIFICATION_ID, notification("Recording " + geometry));
		Log.i(TAG, "recording started: " + files.partial + ", source=" + sidecar.sourceWidth + "x" + sidecar.sourceHeight +
			" capture=" + geometry + "@" + settings.frameRate + " AVC " + settings.bitRateBps + "bps (" + settings.source() + ")");

		drainThread = new Thread(this::drainEncoder, "hypxr-recorder-drain");
		drainThread.start();
		watchdogHandler.postDelayed(progressWatchdog, WATCHDOG_INTERVAL_MS);
	}

	// Everything the recorder can learn about the surface it is about to
	// mirror. The three answers are recorded separately on purpose: nobody has
	// yet established which of them Meta's capture properties move, and a run
	// where they disagree is the evidence that settles it.
	@SuppressWarnings("deprecation")
	private void readCaptureSource()
	{
		DisplayManager displays = (DisplayManager)getSystemService(Context.DISPLAY_SERVICE);
		Display display = displays == null ? null : displays.getDisplay(Display.DEFAULT_DISPLAY);
		if (display == null)
			throw new IllegalStateException("no default display to capture");

		DisplayMetrics metrics = new DisplayMetrics();
		display.getRealMetrics(metrics);
		sidecar.sourceWidth = metrics.widthPixels;
		sidecar.sourceHeight = metrics.heightPixels;
		sidecar.densityDpi = metrics.densityDpi;
		sidecar.displayRefreshRateHz = display.getRefreshRate();

		Display.Mode mode = display.getMode();
		if (mode != null)
		{
			sidecar.displayModeWidth = mode.getPhysicalWidth();
			sidecar.displayModeHeight = mode.getPhysicalHeight();
		}

		if (Build.VERSION.SDK_INT >= 30)
		{
			WindowManager windowManager = (WindowManager)getSystemService(Context.WINDOW_SERVICE);
			if (windowManager != null)
			{
				android.graphics.Rect bounds = windowManager.getCurrentWindowMetrics().getBounds();
				sidecar.windowMetricsWidth = bounds.width();
				sidecar.windowMetricsHeight = bounds.height();
			}
		}

		Log.i(TAG, "capture source: metrics=" + sidecar.sourceWidth + "x" + sidecar.sourceHeight +
			" mode=" + sidecar.displayModeWidth + "x" + sidecar.displayModeHeight +
			" window=" + sidecar.windowMetricsWidth + "x" + sidecar.windowMetricsHeight +
			" density=" + sidecar.densityDpi + " refresh=" + sidecar.displayRefreshRateHz);
	}

	// A reshaped source can be far larger than the near-square view this
	// recorder was written against -- a stereo capture surface is 3840x1920 --
	// so the encoder's own limits, not an assumption, decide what fits.
	private HypxrCaptureGeometry fitToEncoder(MediaCodec encoder, int maximumWidth)
	{
		int maximumHeight = 0;
		int widthAlignment = 2;
		int heightAlignment = 2;
		MediaCodecInfo.VideoCapabilities capabilities = null;
		try
		{
			capabilities = encoder.getCodecInfo()
				.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)
				.getVideoCapabilities();
			widthAlignment = Math.max(2, capabilities.getWidthAlignment());
			heightAlignment = Math.max(2, capabilities.getHeightAlignment());
			int encoderWidth = capabilities.getSupportedWidths().getUpper();
			maximumHeight = capabilities.getSupportedHeights().getUpper();
			if (encoderWidth < maximumWidth)
			{
				sidecar.geometryNotes.add("encoder width limit " + encoderWidth + " below requested " + maximumWidth);
				maximumWidth = encoderWidth;
			}
		}
		catch (Exception e)
		{
			Log.w(TAG, "cannot read encoder limits; assuming two-pixel alignment", e);
			sidecar.geometryNotes.add("encoder limits unavailable: " + e);
			capabilities = null;
		}

		HypxrCaptureGeometry geometry = HypxrCaptureGeometry.fit(sidecar.sourceWidth, sidecar.sourceHeight,
			maximumWidth, maximumHeight, widthAlignment, heightAlignment);

		// Width and height can each be supported while the pair is not. Give
		// up capture area rather than let configure() throw.
		int attemptWidth = maximumWidth;
		while (capabilities != null && !sizeSupported(capabilities, geometry) && attemptWidth > HypxrCaptureRequest.MINIMUM_WIDTH_PX)
		{
			attemptWidth /= 2;
			HypxrCaptureGeometry smaller = HypxrCaptureGeometry.fit(sidecar.sourceWidth, sidecar.sourceHeight,
				attemptWidth, maximumHeight, widthAlignment, heightAlignment);
			sidecar.geometryNotes.add("encoder refused " + geometry + "; trying " + smaller);
			geometry = smaller;
		}

		if (geometry.width != sidecar.sourceWidth || geometry.height != sidecar.sourceHeight)
			sidecar.geometryNotes.add("source " + sidecar.sourceWidth + "x" + sidecar.sourceHeight + " captured as " + geometry);
		return geometry;
	}

	private static boolean sizeSupported(MediaCodecInfo.VideoCapabilities capabilities, HypxrCaptureGeometry geometry)
	{
		try
		{
			return capabilities.isSizeSupported(geometry.width, geometry.height);
		}
		catch (Exception e)
		{
			Log.w(TAG, "encoder cannot answer for " + geometry + "; using it anyway", e);
			return true;
		}
	}

	private void drainEncoder()
	{
		MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
		boolean inputEnded = false;
		long drainDeadlineMs = Long.MAX_VALUE;
		try
		{
			while (true)
			{
				if (stopping.get() && !inputEnded)
				{
					codec.signalEndOfInputStream();
					inputEnded = true;
					drainDeadlineMs = SystemClock.elapsedRealtime() + 5000;
				}
				if (inputEnded && SystemClock.elapsedRealtime() > drainDeadlineMs)
					throw new IOException("encoder did not finish within 5 seconds");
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
					if (output != null && muxerStarted && info.size > 0 && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0)
					{
						output.position(info.offset);
						output.limit(info.offset + info.size);
						muxer.writeSampleData(trackIndex, output, info);
						progress.sample(SystemClock.elapsedRealtime());
					}
					codec.releaseOutputBuffer(index, false);
					if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0)
						break;
				}
			}
			finishCapture(null);
		}
		catch (Exception e)
		{
			finishCapture(e);
		}
	}

	private void requestStop(String reason)
	{
		if (reason != null)
			stopReason = reason;
		HypxrRecorderController.STATE.requestStop(stopReason);
		if (!stopping.compareAndSet(false, true))
			return;
		if (codec == null)
			finishCapture(null);
	}

	private synchronized void finishCapture(Exception failure)
	{
		if (!finishGate.enter())
			return;
		stopping.set(true);
		watchdogHandler.removeCallbacks(progressWatchdog);
		boolean producedTrack = muxerStarted;
		long elapsedMs = startedAtMs == 0 ? 0 : SystemClock.elapsedRealtime() - startedAtMs;
		if (display != null)
		{
			try
			{
				display.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "virtual display release failed", e);
				if (failure == null)
					failure = e;
			}
			display = null;
			displayCallback = null;
		}
		if (projection != null)
		{
			MediaProjection saved = projection;
			projection = null;
			if (callbackRegistration != null)
			{
				callbackRegistration.clear();
				if (callbackRegistration.failure() != null)
					Log.w(TAG, "projection callback cleanup failed", callbackRegistration.failure());
				callbackRegistration = null;
				projectionCallback = null;
			}
			try
			{
				saved.stop();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "projection stop failed", e);
				if (failure == null)
					failure = e;
			}
		}
		if (codec != null)
		{
			try
			{
				codec.stop();
			}
			catch (Exception e)
			{
				Log.w(TAG, "codec stop failed", e);
			}
			try
			{
				codec.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "codec release failed", e);
				if (failure == null)
					failure = e;
			}
			codec = null;
		}
		if (inputSurface != null)
		{
			try
			{
				inputSurface.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "input surface release failed", e);
				if (failure == null)
					failure = e;
			}
			inputSurface = null;
		}
		if (muxer != null)
		{
			try
			{
				if (muxerStarted)
					muxer.stop();
			}
			catch (Exception e)
			{
				if (failure == null)
					failure = e;
			}
			try
			{
				muxer.release();
			}
			catch (RuntimeException e)
			{
				Log.w(TAG, "muxer release failed", e);
				if (failure == null)
					failure = e;
			}
			muxer = null;
		}
		muxerStarted = false;

		if (failure == null && producedTrack && files != null)
		{
			try
			{
				files.finalizeVideo();
				writeMetadata(elapsedMs, null);
			}
			catch (Exception e)
			{
				failure = e;
			}
		}
		else if (files != null)
			writeMetadata(elapsedMs, failure == null ? "encoder produced no track" : failure.toString());

		String detail = failure == null ? "stopped: " + stopReason : "failed: " + failure;
		String output = files == null ? null : outputFile(files).getAbsolutePath();
		if (failure == null)
			HypxrRecorderController.STATE.stopped(detail, output);
		else
			HypxrRecorderController.STATE.failed(detail, output);
		writeStatus(this, HypxrRecorderController.STATE, files);
		Log.i(TAG, detail + (files == null ? "" : "; output=" + outputFile(files)));
		stopForeground(true);
		stopSelf();
	}

	private void fail(String message, Exception error)
	{
		if (error == null)
			Log.e(TAG, message);
		else
			Log.e(TAG, message, error);
		stopping.set(true);
		finishCapture(error == null ? new IOException(message) : error);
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
		manager.createNotificationChannel(new NotificationChannel(CHANNEL, "HypXR recording", NotificationManager.IMPORTANCE_LOW));
		Intent stop = new Intent(this, HypxrRecorderService.class).setAction(ACTION_END).putExtra(EXTRA_STOP_REASON, "notification");
		PendingIntent pendingStop = PendingIntent.getService(this, 0, stop, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);
		Notification.Builder builder = new Notification.Builder(this, CHANNEL);
		return builder.setSmallIcon(R.mipmap.ic_wivrn_launcher)
			.setContentTitle("HypXR Recorder")
			.setContentText(text)
			.setOngoing(true)
			.addAction(new Notification.Action.Builder(null, "Stop", pendingStop).build())
			.build();
	}

	private void writeMetadata(long elapsedMs, String error)
	{
		if (files == null)
			return;
		sidecar.samples = progress.sampleCount();
		sidecar.elapsedMs = elapsedMs;
		sidecar.firstSampleDelayMs = progress.firstSampleDelayMs();
		sidecar.lastSampleElapsedMs = progress.lastSampleElapsedMs();
		sidecar.maximumGapMs = progress.maximumGapMs();
		sidecar.stopReason = stopReason;
		sidecar.error = error;
		writeFile(files.metadata, sidecar.render());
	}

	static void writeStatus(Context context, HypxrRecorderStateMachine state, HypxrRecordingFiles files)
	{
		File directory = HypxrRecordingFiles.directory(context);
		if (directory == null)
			return;
		if (!directory.isDirectory() && !directory.mkdirs())
			return;
		HypxrRecorderStateMachine.Snapshot snapshot = state.snapshot();
		String outputPath = files == null ? snapshot.output : outputFile(files).getAbsolutePath();
		String output = outputPath == null ? "null" : "\"" + jsonEscape(outputPath) + "\"";
		String json = "{\n  \"state\": \"" + snapshot.state.name().toLowerCase(Locale.ROOT) + "\",\n  \"result\": \"" + snapshot.result.name().toLowerCase(Locale.ROOT) + "\",\n  \"detail\": \"" + jsonEscape(snapshot.detail) + "\",\n  \"output\": " + output + "\n}\n";
		writeFile(new File(directory, "status.json"), json);
	}

	private static void writeFile(File file, String contents)
	{
		File temporary = new File(file.getParentFile(), file.getName() + ".tmp");
		try (FileOutputStream stream = new FileOutputStream(temporary))
		{
			stream.write(contents.getBytes(StandardCharsets.UTF_8));
			stream.getFD().sync();
		}
		catch (IOException e)
		{
			Log.e(TAG, "cannot write " + file, e);
			return;
		}
		try
		{
			Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
		}
		catch (AtomicMoveNotSupportedException e)
		{
			try
			{
				Files.move(temporary.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING);
			}
			catch (IOException fallbackError)
			{
				Log.e(TAG, "cannot replace " + file, fallbackError);
			}
		}
		catch (IOException e)
		{
			Log.e(TAG, "cannot replace " + file, e);
		}
	}

	private static File outputFile(HypxrRecordingFiles recordingFiles)
	{
		return recordingFiles.completed.exists() ? recordingFiles.completed : recordingFiles.partial;
	}

	private static String jsonEscape(String input)
	{
		return input.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n");
	}
}
