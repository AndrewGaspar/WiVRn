package org.meumeu.wivrn;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

public final class HypxrRecorderCommandReceiver extends BroadcastReceiver
{
	private static final String TAG = "HypxrRecorder";

	@Override
	public void onReceive(Context context, Intent intent)
	{
		if (!HypxrRecorderController.enabled(context) || intent == null)
			return;
		if (HypxrRecorderController.ACTION_STOP.equals(intent.getAction()))
		{
			Log.i(TAG, "received background stop command");
			HypxrRecorderController.stop(context, "adb-command");
		}
	}
}
