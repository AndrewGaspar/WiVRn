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
	public void onNewIntent(android.content.Intent intent)
	{
		super.onNewIntent(intent);
		nativeOnNewIntent(intent);
		HypxrRecorderController.handleIntent(this, intent);
	}

	private native void nativeOnNewIntent(android.content.Intent intent);

	@Override
	public void onActivityResult(int requestCode, int resultCode, android.content.Intent data)
	{
		super.onActivityResult(requestCode, resultCode, data);
		if (!HypxrRecorderController.handleActivityResult(this, requestCode, resultCode, data))
			nativeOnActivityResult(requestCode, resultCode, data);
	}

	private native void nativeOnActivityResult(int requestCode, int resultCode, android.content.Intent data);

	private android.content.BroadcastReceiver BatteryInfoReceiver = null;

	@Override
	protected void onCreate(android.os.Bundle savedInstanceState)
	{
		super.onCreate(savedInstanceState);

		this.BatteryInfoReceiver = new BroadcastReceiver();

		this.registerReceiver(this.BatteryInfoReceiver, new android.content.IntentFilter(android.content.Intent.ACTION_BATTERY_CHANGED));
		HypxrRecorderController.handleIntent(this, getIntent());
	}
}
