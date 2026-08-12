package org.meumeu.wivrn;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.media.projection.MediaProjectionManager;
import android.util.Log;
import android.widget.Toast;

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

	static void handleIntent(Activity activity, Intent intent)
	{
		if (intent == null || intent.getAction() == null)
			return;
		String action = intent.getAction();
		if (!action.startsWith("org.meumeu.wivrn.HYPXR_RECORD_"))
			return;
		// Do not replay a developer command if Android recreates the Activity.
		intent.setAction(null);
		if (!enabled(activity))
		{
			report(activity, "hypxrrecorder probe is disabled in this build");
			return;
		}
		if (ACTION_START.equals(action))
			requestConsent(activity);
		else if (ACTION_STOP.equals(action))
			stop(activity, "user");
		else if (ACTION_STATUS.equals(action))
			report(activity, status());
	}

	private static void requestConsent(Activity activity)
	{
		if (!STATE.requestStart())
		{
			report(activity, "start ignored: " + status());
			return;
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
			STATE.stopped("consent UI failed: " + e);
			HypxrRecorderService.writeStatus(activity, STATE, null);
			Log.e(TAG, "cannot show capture consent", e);
		}
	}

	static boolean handleActivityResult(Activity activity, int requestCode, int resultCode, Intent data)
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
		try
		{
			activity.startForegroundService(service);
		}
		catch (RuntimeException e)
		{
			STATE.stopped("service start failed: " + e);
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
		Intent service = new Intent(context, HypxrRecorderService.class);
		service.setAction(HypxrRecorderService.ACTION_END);
		service.putExtra(HypxrRecorderService.EXTRA_STOP_REASON, reason);
		context.startService(service);
	}

	static String status()
	{
		return "state=" + STATE.state().name().toLowerCase() + " detail=" + STATE.detail();
	}

	static void report(Context context, String message)
	{
		Log.i(TAG, message);
		Toast.makeText(context, "HypXR Recorder: " + message, Toast.LENGTH_LONG).show();
	}
}
