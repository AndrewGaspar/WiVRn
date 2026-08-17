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

	// The device-side take: the headset's own passthrough cameras and raw
	// microphone. The camera arguments are only read for a start; the three
	// clock readings are sampled by the client immediately before this call and
	// are what lets the take convert Camera2's sensor timestamps into the
	// XrTime the client stamps its streamed packets with.
	public android.os.Bundle hypxrDeviceTake(int command, boolean cameras, boolean mic, int cameraWidth, int cameraHeight,
	                                         long xrTimeNs, long monotonicNs, long boottimeNs)
	{
		// Called directly, not through the recorder's content provider. The
		// take runs in this process now -- the one holding the immersive
		// session, because Horizon will not deliver passthrough frames to any
		// other -- and a provider call would have reached a second copy of the
		// take's state living in the helper process, which starts nothing.
		return HypxrDeviceTakeController.command(this, command,
			new HypxrTakeRequest(cameras, mic, cameraWidth, cameraHeight),
			new HypxrClockAnchor(xrTimeNs, monotonicNs, boottimeNs));
	}

	private android.content.BroadcastReceiver BatteryInfoReceiver = null;

	@Override
	protected void onCreate(android.os.Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);

		this.BatteryInfoReceiver = new BroadcastReceiver();

		// A take interrupted by this process dying leaves ".partial" files; the
		// provider used to recover that state, and it no longer owns it.
		if (HypxrDeviceTakeController.enabled(this))
			HypxrDeviceTakeController.recoverState(this);

		this.registerReceiver(this.BatteryInfoReceiver, new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
	}
}
