package org.meumeu.wivrn;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.util.Log;

public final class HypxrRecorderConsentActivity extends Activity
{
	private static final String TAG = "HypxrRecorder";
	private boolean requested;
	// Read from the Intent, which Android preserves across recreation, so a
	// recreated consent Activity still starts the capture the host asked for.
	// An "adb shell am start ... --ei hypxr-max-width-px N" carries the same
	// extras when there is no host connection.
	private HypxrCaptureRequest capture = HypxrCaptureRequest.NONE;

	@Override
	protected void onCreate(Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);
		capture = HypxrCaptureExtras.fromIntent(getIntent());
		Log.i(TAG, "consent activity onCreate capture: " + capture);
		if (!HypxrRecorderController.enabled(this))
		{
			finish();
			return;
		}
		if (savedInstanceState != null)
		{
			// Android preserves startActivityForResult routing across Activity
			// recreation. Wait for that result; never create a second consent token.
			if (HypxrRecorderController.STATE.state() == HypxrRecorderStateMachine.State.REQUESTING_CONSENT)
			{
				requested = true;
				Log.i(TAG, "consent activity recreated; awaiting existing request result");
				return;
			}
			Log.w(TAG, "consent activity recreated without a pending recorder request; restarting consent");
		}
		requested = HypxrRecorderController.requestConsent(this);
		if (!requested)
			finish();
	}

	@Override
	protected void onActivityResult(int requestCode, int resultCode, Intent data)
	{
		super.onActivityResult(requestCode, resultCode, data);
		Log.i(TAG, "consent activity result request=" + requestCode + " result=" + resultCode);
		if (HypxrRecorderController.handleActivityResult(this, requestCode, resultCode, data, capture))
			finish();
		else
			Log.w(TAG, "ignoring unrelated activity result request=" + requestCode);
	}

	@Override
	protected void onResume()
	{
		super.onResume();
		Log.i(TAG, "consent activity onResume requested=" + requested);
	}

	@Override
	protected void onPause()
	{
		Log.i(TAG, "consent activity onPause requested=" + requested);
		super.onPause();
	}

	@Override
	protected void onStop()
	{
		Log.i(TAG, "consent activity onStop requested=" + requested);
		super.onStop();
	}

	@Override
	protected void onDestroy()
	{
		Log.i(TAG, "consent activity onDestroy finishing=" + isFinishing());
		super.onDestroy();
	}

	@Override
	public void onWindowFocusChanged(boolean hasFocus)
	{
		super.onWindowFocusChanged(hasFocus);
		Log.i(TAG, "consent activity window focus=" + hasFocus);
	}
}
