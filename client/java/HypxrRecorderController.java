package org.meumeu.wivrn;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.media.projection.MediaProjectionManager;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

import org.json.JSONObject;

final class HypxrRecorderController
{
	static final String ACTION_START = "org.meumeu.wivrn.HYPXR_RECORD_START";
	static final String ACTION_STOP = "org.meumeu.wivrn.HYPXR_RECORD_STOP";
	static final String ACTION_STATUS = "org.meumeu.wivrn.HYPXR_RECORD_STATUS";
	static final int CONSENT_REQUEST = 0x4858;
	static final HypxrRecorderStateMachine STATE = new HypxrRecorderStateMachine();
	private static final String TAG = "HypxrRecorder";

	private HypxrRecorderController()
	{
	}

	static boolean enabled(Context context)
	{
		return context.getResources().getBoolean(R.bool.hypxr_recorder_probe_enabled);
	}

	static boolean requestConsent(Activity activity)
	{
		if (STATE.state() == HypxrRecorderStateMachine.State.IDLE && !STATE.requestStart())
			return false;
		if (STATE.state() != HypxrRecorderStateMachine.State.REQUESTING_CONSENT)
		{
			report(activity, "start ignored: " + status());
			return false;
		}
		HypxrRecorderService.writeStatus(activity, STATE, null);
		MediaProjectionManager manager = (MediaProjectionManager)activity.getSystemService(Context.MEDIA_PROJECTION_SERVICE);
		try
		{
			activity.startActivityForResult(manager.createScreenCaptureIntent(), CONSENT_REQUEST);
			report(activity, "waiting for visible system capture consent");
		}
		catch (RuntimeException e)
		{
			STATE.failed("consent UI failed: " + e, null);
			HypxrRecorderService.writeStatus(activity, STATE, null);
			Log.e(TAG, "cannot show capture consent", e);
			return false;
		}
		return true;
	}

	static boolean startFromControl(Context context, HypxrCaptureRequest capture)
	{
		HypxrRecorderStateMachine.State current = STATE.state();
		if (current != HypxrRecorderStateMachine.State.IDLE)
			return current != HypxrRecorderStateMachine.State.STOPPING;
		if (!STATE.requestStart())
			return false;
		HypxrRecorderService.writeStatus(context, STATE, null);

		Intent consent = new Intent(context, HypxrRecorderConsentActivity.class)
			.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
		// The capture settings travel with the consent Intent rather than in a
		// static: consent can outlive an Activity recreation, and the Intent is
		// the only thing Android promises to hand back.
		HypxrCaptureExtras.putInto(consent, capture);
		try
		{
			context.startActivity(consent);
			return true;
		}
		catch (RuntimeException e)
		{
			STATE.cancelStart("consent activity launch failed: " + e);
			HypxrRecorderService.writeStatus(context, STATE, null);
			Log.e(TAG, "cannot launch capture consent activity", e);
			return false;
		}
	}

	static boolean handleActivityResult(Activity activity, int requestCode, int resultCode, Intent data, HypxrCaptureRequest capture)
	{
		if (requestCode != CONSENT_REQUEST)
			return false;
		boolean granted = resultCode == Activity.RESULT_OK && data != null;
		if (!STATE.consentResult(granted))
		{
			report(activity, "capture consent denied");
			HypxrRecorderService.writeStatus(activity, STATE, null);
			return true;
		}
		HypxrRecorderService.writeStatus(activity, STATE, null);

		Intent service = new Intent(activity, HypxrRecorderService.class);
		service.setAction(HypxrRecorderService.ACTION_BEGIN);
		service.putExtra(HypxrRecorderService.EXTRA_RESULT_CODE, resultCode);
		service.putExtra(HypxrRecorderService.EXTRA_RESULT_DATA, data);
		HypxrCaptureExtras.putInto(service, capture == null ? HypxrCaptureRequest.NONE : capture);
		try
		{
			activity.startForegroundService(service);
		}
		catch (RuntimeException e)
		{
			STATE.failed("service start failed: " + e, null);
			HypxrRecorderService.writeStatus(activity, STATE, null);
			Log.e(TAG, "cannot start capture service", e);
		}
		return true;
	}

	static void stop(Context context, String reason)
	{
		if (!STATE.requestStop(reason))
		{
			report(context, "stop ignored: " + status());
			return;
		}
		dispatchStop(context, reason);
	}

	private static void dispatchStop(Context context, String reason)
	{
		Intent service = new Intent(context, HypxrRecorderService.class);
		service.setAction(HypxrRecorderService.ACTION_END);
		service.putExtra(HypxrRecorderService.EXTRA_STOP_REASON, reason);
		context.startService(service);
	}

	static void stopFromControl(Context context)
	{
		if (!STATE.requestStop("host-command"))
			return;
		try
		{
			dispatchStop(context, "host-command");
		}
		catch (RuntimeException e)
		{
			STATE.stopDispatchFailed(e.toString());
			HypxrRecorderService.writeStatus(context, STATE, null);
			throw e;
		}
	}

	static void recoverState(Context context)
	{
		File directory = HypxrRecordingFiles.directory(context);
		if (directory == null)
			return;
		File status = new File(directory, "status.json");
		if (!status.isFile())
			return;
		try
		{
			JSONObject json = new JSONObject(new String(Files.readAllBytes(status.toPath()), StandardCharsets.UTF_8));
			String previousState = json.optString("state", "idle");
			String detail = json.optString("detail", "ready");
			String output = json.isNull("output") ? null : json.optString("output", null);
			HypxrRecorderStateMachine.Result result = persistedResult(json.optString("result", ""), detail);
			if (!"idle".equals(previousState))
			{
				detail = "interrupted: recorder process restarted from " + previousState;
				result = HypxrRecorderStateMachine.Result.INTERNAL_ERROR;
			}
			STATE.recoverIdle(detail, output, result);
			HypxrRecorderService.writeStatus(context, STATE, null);
		}
		catch (Exception e)
		{
			Log.w(TAG, "cannot recover recorder status", e);
		}
	}

	private static HypxrRecorderStateMachine.Result persistedResult(String value, String detail)
	{
		if ("rejected".equals(value) || "consent denied".equals(detail))
			return HypxrRecorderStateMachine.Result.REJECTED;
		if ("internal_error".equals(value) || detail.startsWith("failed:") || detail.startsWith("interrupted:") || detail.contains(" failed:"))
			return HypxrRecorderStateMachine.Result.INTERNAL_ERROR;
		return HypxrRecorderStateMachine.Result.OK;
	}

	static String status()
	{
		HypxrRecorderStateMachine.Snapshot snapshot = STATE.snapshot();
		return "state=" + snapshot.state.name().toLowerCase() + " detail=" + snapshot.detail;
	}

	static void report(Context context, String message)
	{
		Log.i(TAG, message);
		Toast.makeText(context, "HypXR Recorder: " + message, Toast.LENGTH_LONG).show();
	}
}
