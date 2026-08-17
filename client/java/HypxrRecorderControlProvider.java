package org.meumeu.wivrn;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.net.Uri;
import android.os.Binder;
import android.os.Bundle;
import android.os.Process;

public final class HypxrRecorderControlProvider extends ContentProvider
{
	static final String METHOD_START = "start";
	static final String METHOD_STOP = "stop";
	static final String METHOD_STATUS = "status";
	// The device-side take is a second, independent lifecycle behind the same
	// private control surface: same process, same output directory, its own
	// state. Neither set of verbs touches the other's recording.
	static final String METHOD_TAKE_START = "take-start";
	static final String METHOD_TAKE_STOP = "take-stop";
	static final String METHOD_TAKE_STATUS = "take-status";
	static final String KEY_RESULT = "result";
	static final String KEY_STATE = "state";
	static final String KEY_DETAIL = "detail";
	static final String KEY_OUTPUT = "output";

	static final int RESULT_OK = 0;
	static final int RESULT_UNSUPPORTED = 1;
	static final int RESULT_REJECTED = 2;
	static final int RESULT_INTERNAL_ERROR = 3;

	@Override
	public boolean onCreate()
	{
		HypxrRecorderController.recoverState(getContext());
		HypxrDeviceTakeController.recoverState(getContext());
		return true;
	}

	@Override
	public Bundle call(String method, String arg, Bundle extras)
	{
		if (Binder.getCallingUid() != Process.myUid())
			throw new SecurityException("HypXR recorder control is private to WiVRn");
		if (!HypxrRecorderController.enabled(getContext()))
			return response(RESULT_UNSUPPORTED, "recorder support is disabled in this APK");

		try
		{
			if (METHOD_TAKE_START.equals(method) || METHOD_TAKE_STOP.equals(method) || METHOD_TAKE_STATUS.equals(method))
				return take(method, extras);

			if (METHOD_START.equals(method))
			{
				if (!HypxrRecorderController.startFromControl(getContext(), HypxrCaptureExtras.fromBundle(extras)))
				{
					HypxrRecorderStateMachine.Snapshot snapshot = HypxrRecorderController.STATE.snapshot();
					int result = resultCode(snapshot.result);
					return response(result == RESULT_OK ? RESULT_REJECTED : result, snapshot.detail, snapshot);
				}
			}
			else if (METHOD_STOP.equals(method))
				HypxrRecorderController.stopFromControl(getContext());
			else if (!METHOD_STATUS.equals(method))
				return response(RESULT_REJECTED, "unknown recorder command");
			HypxrRecorderStateMachine.Snapshot snapshot = HypxrRecorderController.STATE.snapshot();
			int result = METHOD_STATUS.equals(method) ? resultCode(snapshot.result) : RESULT_OK;
			return response(result, snapshot.detail, snapshot);
		}
		catch (RuntimeException e)
		{
			return response(RESULT_INTERNAL_ERROR, e.toString());
		}
	}

	private Bundle take(String method, Bundle extras)
	{
		try
		{
			return takeCommand(method, extras);
		}
		catch (RuntimeException e)
		{
			// Answered from the take's own state machine. The outer handler
			// would have described the MediaProjection recorder instead, which
			// is a different subsystem with a different output name.
			return response(RESULT_INTERNAL_ERROR, e.toString(), HypxrDeviceTakeController.STATE.snapshot());
		}
	}

	private Bundle takeCommand(String method, Bundle extras)
	{
		if (METHOD_TAKE_START.equals(method))
		{
			boolean started = HypxrDeviceTakeController.startFromControl(getContext(),
				HypxrTakeExtras.requestFromBundle(extras), HypxrTakeExtras.anchorFromBundle(extras));
			if (!started)
			{
				HypxrRecorderStateMachine.Snapshot snapshot = HypxrDeviceTakeController.STATE.snapshot();
				int result = resultCode(snapshot.result);
				return response(result == RESULT_OK ? RESULT_REJECTED : result, snapshot.detail, snapshot);
			}
		}
		else if (METHOD_TAKE_STOP.equals(method))
			HypxrDeviceTakeController.stopFromControl(getContext());

		HypxrRecorderStateMachine.Snapshot snapshot = HypxrDeviceTakeController.STATE.snapshot();
		int result = METHOD_TAKE_STATUS.equals(method) ? resultCode(snapshot.result) : RESULT_OK;
		return response(result, snapshot.detail, snapshot);
	}

	private static int resultCode(HypxrRecorderStateMachine.Result result)
	{
		switch (result)
		{
			case OK: return RESULT_OK;
			case REJECTED: return RESULT_REJECTED;
			case INTERNAL_ERROR: return RESULT_INTERNAL_ERROR;
			default: return RESULT_INTERNAL_ERROR;
		}
	}

	private static Bundle response(int result, String detail)
	{
		return response(result, detail, HypxrRecorderController.STATE.snapshot());
	}

	private static Bundle response(int result, String detail, HypxrRecorderStateMachine.Snapshot snapshot)
	{
		Bundle bundle = new Bundle();
		bundle.putInt(KEY_RESULT, result);
		bundle.putInt(KEY_STATE, result == RESULT_UNSUPPORTED ? 0 : stateCode(snapshot.state));
		bundle.putString(KEY_DETAIL, detail);
		String output = snapshot.output;
		if (output != null)
			bundle.putString(KEY_OUTPUT, output);
		return bundle;
	}

	private static int stateCode(HypxrRecorderStateMachine.State state)
	{
		switch (state)
		{
			case IDLE: return 1;
			case REQUESTING_CONSENT: return 2;
			case STARTING: return 3;
			case RECORDING: return 4;
			case STOPPING: return 5;
			default: return 0;
		}
	}

	@Override public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) { return null; }
	@Override public String getType(Uri uri) { return null; }
	@Override public Uri insert(Uri uri, ContentValues values) { throw new UnsupportedOperationException(); }
	@Override public int delete(Uri uri, String selection, String[] selectionArgs) { throw new UnsupportedOperationException(); }
	@Override public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) { throw new UnsupportedOperationException(); }
}
