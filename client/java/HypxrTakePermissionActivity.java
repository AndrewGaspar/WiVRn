package org.meumeu.wivrn;

import android.app.Activity;
import android.os.Bundle;
import android.util.Log;

/**
 * The one-time runtime permission prompt for the passthrough cameras.
 *
 * It is a separate Activity in the recorder process for the same reason the
 * capture consent one is: delivering it to the immersive NativeActivity would
 * move the Quest OpenXR session's focus and visibility state, and a filming
 * feature that disturbs the session it is filming is not much of a feature.
 *
 * It runs at most once per install. Android remembers the grant, and the take
 * controller only asks when the permission is actually missing.
 */
public final class HypxrTakePermissionActivity extends Activity
{
	private static final String TAG = "HypxrTake";
	private boolean requested;
	private boolean answered;

	@Override
	protected void onCreate(Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);
		if (!HypxrDeviceTakeController.enabled(this))
		{
			finish();
			return;
		}

		if (savedInstanceState != null)
		{
			// Android preserves requestPermissions routing across Activity
			// recreation. Wait for that result rather than asking twice.
			Log.i(TAG, "permission activity recreated; awaiting the existing request result");
			requested = true;
			return;
		}

		try
		{
			// Both permissions in one request: Android shows one dialog per
			// permission but only one request may be outstanding, and Meta's
			// own guidance is to ask for everything from a single place.
			requestPermissions(HypxrTakePermission.PERMISSIONS, HypxrDeviceTakeController.PERMISSION_REQUEST);
			requested = true;
		}
		catch (RuntimeException e)
		{
			Log.e(TAG, "cannot ask for the headset camera permission", e);
			HypxrDeviceTakeController.handlePermissionResult(this, HypxrDeviceTakeController.PERMISSION_REQUEST);
			finish();
		}
	}

	@Override
	public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults)
	{
		super.onRequestPermissionsResult(requestCode, permissions, grantResults);
		Log.i(TAG, "permission activity result request=" + requestCode + " requested=" + requested);
		answered = true;
		// The controller re-reads the granted state rather than trusting the
		// result array: two permissions are asked for, either grant is enough,
		// and the OS is the authority on which one stuck.
		HypxrDeviceTakeController.handlePermissionResult(this, requestCode);
		finish();
	}

	@Override
	protected void onDestroy()
	{
		super.onDestroy();
		// A dialog that goes away without an answer -- the task swiped, the
		// process killed, a recreation Android did not re-route -- must not
		// leave a take waiting for a result that is never coming. The
		// controller re-reads the permission itself, so an answer that did
		// arrive is not lost by asking again here.
		if (!answered)
		{
			Log.w(TAG, "permission activity destroyed without a result");
			HypxrDeviceTakeController.handlePermissionResult(this, HypxrDeviceTakeController.PERMISSION_REQUEST);
		}
	}
}
