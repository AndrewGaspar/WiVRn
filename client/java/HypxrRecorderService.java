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
	private static final int FRAME_RATE = 60;
	private static final int BIT_RATE = 16_000_000;

	private final AtomicBoolean stopping = new AtomicBoolean();
	private MediaProjection projection;
	private MediaProjection.Callback projectionCallback;
	private HypxrCallbackRegistration callbackRegistration;
	private VirtualDisplay display;
	private MediaCodec codec;
	private MediaMuxer muxer;
	private Surface inputSurface;
	private Thread drainThread;
	private HypxrRecordingFiles files;
	private boolean muxerStarted;
	private int trackIndex = -1;
	private int width;
	private int height;
	private int density;
	private long startedAtMs;
	private long sampleCount;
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
			begin(intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED), resultData);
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

	private void begin(int resultCode, Intent resultData) throws IOException
	{
		if (projection != null)
			throw new IllegalStateException("capture already active");

		DisplayMetrics metrics = new DisplayMetrics();
		WindowManager windowManager = (WindowManager)getSystemService(Context.WINDOW_SERVICE);
		windowManager.getDefaultDisplay().getRealMetrics(metrics);
		width = metrics.widthPixels & ~1;
		height = metrics.heightPixels & ~1;
		density = metrics.densityDpi;
		if (width <= 0 || height <= 0)
			throw new IOException("invalid display dimensions " + width + "x" + height);

		File base = getExternalFilesDir(Environment.DIRECTORY_MOVIES);
		if (base == null)
			throw new IOException("external Movies directory unavailable");
		files = new HypxrRecordingFiles(new File(base, "HypXRRecorder"), new Date());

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

		MediaFormat format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height);
		format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
		format.setInteger(MediaFormat.KEY_BIT_RATE, BIT_RATE);
		format.setInteger(MediaFormat.KEY_FRAME_RATE, FRAME_RATE);
		format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
		codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
		codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
		inputSurface = codec.createInputSurface();
		muxer = new MediaMuxer(files.partial.getAbsolutePath(), MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
		codec.start();

		display = projection.createVirtualDisplay("HypXR Recorder", width, height, density,
			DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR, inputSurface, null, null);
		if (display == null)
			throw new IOException("MediaProjection did not create a virtual display");

		startedAtMs = SystemClock.elapsedRealtime();
		if (!HypxrRecorderController.STATE.recordingStarted())
			throw new IllegalStateException("recorder state changed during setup");
		writeStatus(this, HypxrRecorderController.STATE, files);
		startForeground(NOTIFICATION_ID, notification("Recording " + width + "x" + height));
		Log.i(TAG, "recording started: " + files.partial + ", " + width + "x" + height + "@" + FRAME_RATE + " AVC");

		drainThread = new Thread(this::drainEncoder, "hypxr-recorder-drain");
		drainThread.start();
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
						sampleCount++;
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
		long elapsedMs = startedAtMs == 0 ? 0 : SystemClock.elapsedRealtime() - startedAtMs;
		if (display != null)
		{
			display.release();
			display = null;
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
			saved.stop();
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
			codec.release();
			codec = null;
		}
		if (inputSurface != null)
		{
			inputSurface.release();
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
			muxer.release();
			muxer = null;
		}

		if (failure == null && muxerStarted && files != null)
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
		HypxrRecorderController.STATE.stopped(detail);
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
		double cadence = elapsedMs <= 0 ? 0 : sampleCount * 1000.0 / elapsedMs;
		String json = String.format(Locale.ROOT,
			"{\n  \"backend\": \"android-mediaprojection\",\n  \"codec\": \"video/avc\",\n  \"width\": %d,\n  \"height\": %d,\n  \"density_dpi\": %d,\n  \"requested_fps\": %d,\n  \"samples\": %d,\n  \"elapsed_ms\": %d,\n  \"measured_fps\": %.3f,\n  \"audio\": false,\n  \"stop_reason\": \"%s\",\n  \"error\": %s\n}\n",
			width, height, density, FRAME_RATE, sampleCount, elapsedMs, cadence, jsonEscape(stopReason),
			error == null ? "null" : "\"" + jsonEscape(error) + "\"");
		writeFile(files.metadata, json);
	}

	static void writeStatus(Context context, HypxrRecorderStateMachine state, HypxrRecordingFiles files)
	{
		File base = context.getExternalFilesDir(Environment.DIRECTORY_MOVIES);
		if (base == null)
			return;
		File directory = new File(base, "HypXRRecorder");
		if (!directory.isDirectory() && !directory.mkdirs())
			return;
		String output = files == null ? "null" : "\"" + jsonEscape(outputFile(files).getAbsolutePath()) + "\"";
		String json = "{\n  \"state\": \"" + state.state().name().toLowerCase(Locale.ROOT) + "\",\n  \"detail\": \"" + jsonEscape(state.detail()) + "\",\n  \"output\": " + output + "\n}\n";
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
