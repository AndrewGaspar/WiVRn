package org.meumeu.wivrn;

public class MainActivity extends android.app.NativeActivity
{
	static
	{
		System.loadLibrary("wivrn");
	}

	@Override
	public native void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults);

	@Override
	public native void onNewIntent(android.content.Intent intent);

	@Override
	public native void onActivityResult(int requestCode, int resultCode, android.content.Intent data);

	public boolean hypxrRecorderControlEnabled()
	{
		return HypxrRecorderController.enabled(this);
	}

	// Absolute path of the recorder output directory, or an empty string when
	// this build has no recorder. The connected client reads finished
	// recordings from here directly: they are this application's own files, so
	// no cross-process call and no storage permission is involved.
	public String hypxrRecorderDirectory()
	{
		if (!HypxrRecorderController.enabled(this))
			return "";
		java.io.File directory = HypxrRecordingFiles.directory(this);
		return directory == null ? "" : directory.getAbsolutePath();
	}

	// The capture arguments are only read for a start command; zero means the
	// host asked for nothing and this build's own defaults apply.
	public android.os.Bundle hypxrRecorderCommand(int command, int maxWidthPx, int fps, int bitRateBps)
	{
		String method;
		switch (command)
		{
			case 0: method = HypxrRecorderControlProvider.METHOD_START; break;
			case 1: method = HypxrRecorderControlProvider.METHOD_STOP; break;
			case 2: method = HypxrRecorderControlProvider.METHOD_STATUS; break;
			default: throw new IllegalArgumentException("unknown recorder command " + command);
		}
		android.net.Uri uri = android.net.Uri.parse("content://" + getPackageName() + ".hypxrrecorder.control");
		android.os.Bundle extras = HypxrCaptureExtras.toBundle(new HypxrCaptureRequest(maxWidthPx, fps, bitRateBps));
		return getContentResolver().call(uri, method, null, extras);
	}

	private android.content.BroadcastReceiver BatteryInfoReceiver = null;

	@Override
	protected void onCreate(android.os.Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);

		this.BatteryInfoReceiver = new BroadcastReceiver();

		this.registerReceiver(this.BatteryInfoReceiver, new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
	}
}
