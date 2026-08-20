package org.meumeu.wivrn;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.util.Log;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Date;

import org.json.JSONObject;

/**
 * The device-side take's lifecycle, kept deliberately apart from the
 * MediaProjection recorder's.
 *
 * The two record different things from different sources and either can run
 * without the other, so they have their own state machines and neither one's
 * stop touches the other. What they do share is the output directory and the
 * transfer machinery, which is the whole point: a take is just more files the
 * host already knows how to pull.
 *
 * The take id is chosen here, before anything can go wrong, and returned to the
 * caller straight away. The native client needs it to name the microphone files
 * it writes in its own process, and it needs it at the moment it asks for the
 * take -- not after a permission dialog the wearer may take a minute to answer.
 */
final class HypxrDeviceTakeController
{
	static final HypxrRecorderStateMachine STATE = new HypxrRecorderStateMachine();
	static final int PERMISSION_REQUEST = 0x4859;
	private static final String TAG = "HypxrTake";

	/** The take being started or recorded, and what it was asked to record. */
	private static String pendingTakeId;
	private static HypxrTakeRequest pendingRequest = HypxrTakeRequest.NONE;
	private static HypxrClockAnchor pendingAnchor = HypxrClockAnchor.NONE;
	private static boolean promptedForPermission;

	private HypxrDeviceTakeController()
	{
	}

	/**
	 * The whole control surface of a take, called straight from the immersive
	 * Activity's JNI entry point.
	 *
	 * There is no cross-process hop any more. The take runs in this process
	 * because Horizon will not deliver passthrough frames to one without a
	 * session, and its state therefore lives here too; a content-provider call
	 * would have driven a second copy of it in the recorder's helper process,
	 * which owns no cameras and would have started nothing.
	 *
	 * Returns the same bundle shape the recorder's control surface answers
	 * with, because the native side reads them with one decoder.
	 */
	static Bundle command(Context context, int command, HypxrTakeRequest request, HypxrClockAnchor anchor)
	{
		if (!enabled(context))
			return HypxrRecorderControlProvider.response(HypxrRecorderControlProvider.RESULT_UNSUPPORTED,
				"recorder support is disabled in this APK", STATE.snapshot());
		try
		{
			switch (command)
			{
				case 0:
					if (!startFromControl(context, request, anchor))
					{
						HypxrRecorderStateMachine.Snapshot rejected = STATE.snapshot();
						int result = HypxrRecorderControlProvider.resultCode(rejected.result);
						return HypxrRecorderControlProvider.response(
							result == HypxrRecorderControlProvider.RESULT_OK
								? HypxrRecorderControlProvider.RESULT_REJECTED
								: result,
							rejected.detail, rejected);
					}
					break;
				case 1:
					stopFromControl(context);
					break;
				case 2:
					break;
				default:
					return HypxrRecorderControlProvider.response(HypxrRecorderControlProvider.RESULT_REJECTED,
						"unknown take command " + command, STATE.snapshot());
			}
			HypxrRecorderStateMachine.Snapshot snapshot = STATE.snapshot();
			int result = command == 2
				? HypxrRecorderControlProvider.resultCode(snapshot.result)
				: HypxrRecorderControlProvider.RESULT_OK;
			return HypxrRecorderControlProvider.response(result, snapshot.detail, snapshot);
		}
		catch (RuntimeException e)
		{
			Log.e(TAG, "take command " + command + " failed", e);
			return HypxrRecorderControlProvider.response(HypxrRecorderControlProvider.RESULT_INTERNAL_ERROR,
				e.toString(), STATE.snapshot());
		}
	}

	static boolean enabled(Context context)
	{
		return HypxrRecorderController.enabled(context);
	}

	/**
	 * What the OS says about the passthrough camera permissions.
	 *
	 * getPermissionInfo is what tells "not granted" apart from "this OS has
	 * never heard of it": checkSelfPermission answers DENIED for both, and a
	 * take that reported a denial the wearer never saw would send someone
	 * hunting through Horizon's settings for a toggle that does not exist.
	 * Passthrough Camera Access arrived in Horizon OS v74, so an OS without the
	 * permission has no passthrough cameras to open either.
	 */
	static HypxrTakePermission.State permissionState(Context context)
	{
		PackageManager packages = context.getPackageManager();
		try
		{
			packages.getPermissionInfo(HypxrTakePermission.PERMISSION, 0);
		}
		catch (PackageManager.NameNotFoundException e)
		{
			return HypxrTakePermission.State.UNSUPPORTED;
		}
		catch (RuntimeException e)
		{
			Log.w(TAG, "cannot query " + HypxrTakePermission.PERMISSION, e);
			return HypxrTakePermission.State.UNSUPPORTED;
		}

		// Either grant is enough to try: Meta's two documents disagree about
		// which one PCA actually enforces, so refusing on the stricter reading
		// would refuse takes that would have worked.
		for (String permission: HypxrTakePermission.PERMISSIONS)
		{
			if (context.checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED)
				return HypxrTakePermission.State.GRANTED;
		}
		return HypxrTakePermission.State.MISSING;
	}

	/** The take id of the current or most recent take, or null. */
	static synchronized String takeId()
	{
		return pendingTakeId;
	}

	static synchronized boolean startFromControl(Context context, HypxrTakeRequest request, HypxrClockAnchor anchor)
	{
		HypxrRecorderStateMachine.State current = STATE.state();
		if (current != HypxrRecorderStateMachine.State.IDLE)
		{
			// Refused, not reported as started. Answering "ok" here would hand
			// the caller the *running* take's id, and the client would then
			// open a microphone track named after a take it did not start and
			// whose record says it has no microphone.
			STATE.setDetail("a take is already " + current.name().toLowerCase());
			return false;
		}
		if (!request.cameras && !request.mic)
		{
			STATE.failed("a take must record at least one of the cameras and the microphone", null);
			return false;
		}
		if (!STATE.requestStart())
			return false;

		File directory = HypxrRecordingFiles.directory(context);
		if (directory == null)
		{
			STATE.failed("external Movies directory unavailable", null);
			return false;
		}

		promptedForPermission = false;
		pendingRequest = request;
		pendingAnchor = anchor;
		pendingTakeId = HypxrTakeFiles.stem(directory, new Date());
		STATE.setOutput(pendingTakeId);

		return proceed(context);
	}

	/**
	 * Decide what the permission allows and act on it. Called when the take is
	 * requested, and again once the wearer has answered the dialog.
	 */
	private static synchronized boolean proceed(Context context)
	{
		HypxrTakePermission.Decision decision = HypxrTakePermission.decide(
			pendingRequest.cameras, pendingRequest.mic, permissionState(context), promptedForPermission);
		Log.i(TAG, "take " + pendingTakeId + " " + pendingRequest + " -> " + decision);

		switch (decision.action)
		{
			case PROMPT:
				promptedForPermission = true;
				STATE.setDetail(decision.detail);
				return requestPermission(context);
			case FAIL:
				STATE.cancelStart(decision.detail);
				return false;
			case WITHOUT_CAMERAS:
				// The request is rewritten rather than annotated: everything
				// downstream reads the request, and a take that still claims to
				// want cameras it cannot open would go looking for them.
				pendingRequest = new HypxrTakeRequest(false, pendingRequest.mic,
					pendingRequest.cameraWidthPx, pendingRequest.cameraHeightPx);
				return begin(context, decision.detail);
			case PROCEED:
			default:
				return begin(context, null);
		}
	}

	private static boolean requestPermission(Context context)
	{
		Intent prompt = new Intent(context, HypxrTakePermissionActivity.class)
			.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
		try
		{
			context.startActivity(prompt);
			return true;
		}
		catch (RuntimeException e)
		{
			STATE.cancelStart("camera permission prompt failed: " + e);
			Log.e(TAG, "cannot launch the camera permission activity", e);
			return false;
		}
	}

	private static boolean begin(Context context, String degradedDetail)
	{
		// The state machine's consent step is the permission dialog. A take
		// that did not need one still passes through it, so that there is one
		// path into STARTING and one meaning for every state the host sees.
		if (STATE.state() == HypxrRecorderStateMachine.State.REQUESTING_CONSENT)
			STATE.consentResult(true);
		if (degradedDetail != null)
			STATE.setDetail(degradedDetail);

		Intent service = new Intent(context, HypxrDeviceTakeService.class)
			.setAction(HypxrDeviceTakeService.ACTION_BEGIN);
		HypxrTakeExtras.putInto(service, pendingRequest, pendingAnchor, pendingTakeId);
		// A take that records less than it was asked for has to say so in its
		// own record, not only in a status somebody has to have been watching.
		if (degradedDetail != null)
			service.putExtra(HypxrTakeExtras.EXTRA_TAKE_NOTE, degradedDetail);
		try
		{
			context.startForegroundService(service);
			return true;
		}
		catch (RuntimeException e)
		{
			STATE.failed("take service start failed: " + e, pendingTakeId);
			Log.e(TAG, "cannot start the take service", e);
			return false;
		}
	}

	/** Called by the permission Activity once the wearer has answered. */
	static synchronized boolean handlePermissionResult(Activity activity, int requestCode)
	{
		if (requestCode != PERMISSION_REQUEST)
			return false;
		if (STATE.state() != HypxrRecorderStateMachine.State.REQUESTING_CONSENT)
		{
			Log.w(TAG, "camera permission result with no take waiting for it");
			return true;
		}
		proceed(activity);
		return true;
	}

	static synchronized void stopFromControl(Context context)
	{
		if (!STATE.requestStop("host-command"))
			return;
		dispatchStop(context, "host-command");
	}

	static void stop(Context context, String reason)
	{
		if (!STATE.requestStop(reason))
			return;
		dispatchStop(context, reason);
	}

	private static void dispatchStop(Context context, String reason)
	{
		Intent service = new Intent(context, HypxrDeviceTakeService.class)
			.setAction(HypxrDeviceTakeService.ACTION_END)
			.putExtra(HypxrDeviceTakeService.EXTRA_STOP_REASON, reason);
		try
		{
			context.startService(service);
		}
		catch (RuntimeException e)
		{
			STATE.stopDispatchFailed(e.toString());
			Log.e(TAG, "cannot stop the take service", e);
			throw e;
		}
	}

	/**
	 * What to say about a take that was running when this process died.
	 *
	 * The recorder process is a separate process precisely so that it can die
	 * without taking the session with it, and a take that was interrupted
	 * leaves ".partial" files behind. Coming back up claiming to be "ready"
	 * would make those files look like a transfer that had not finished rather
	 * than a take that never did.
	 */
	static synchronized void recoverState(Context context)
	{
		File directory = HypxrRecordingFiles.directory(context);
		if (directory == null)
			return;
		File status = new File(directory, HypxrDeviceTakeService.STATUS_FILE);
		if (!status.isFile())
			return;
		try
		{
			JSONObject json = new JSONObject(new String(Files.readAllBytes(status.toPath()), StandardCharsets.UTF_8));
			String previousState = json.optString("state", "idle");
			String detail = json.optString("detail", "ready");
			String take = json.isNull("take") ? null : json.optString("take", null);
			HypxrRecorderStateMachine.Result result = HypxrRecorderStateMachine.Result.OK;
			if (!"idle".equals(previousState))
			{
				detail = "interrupted: recorder process restarted from " + previousState;
				result = HypxrRecorderStateMachine.Result.INTERNAL_ERROR;
			}
			else if (detail.startsWith("failed:") || detail.startsWith("interrupted:"))
				result = HypxrRecorderStateMachine.Result.INTERNAL_ERROR;
			STATE.recoverIdle(detail, take, result);
			pendingTakeId = take;
			HypxrDeviceTakeService.writeStatus(context, STATE);
		}
		catch (Exception e)
		{
			Log.w(TAG, "cannot recover take status", e);
		}
	}

	static String status()
	{
		HypxrRecorderStateMachine.Snapshot snapshot = STATE.snapshot();
		return "state=" + snapshot.state.name().toLowerCase() + " detail=" + snapshot.detail;
	}
}
