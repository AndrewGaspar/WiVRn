package org.meumeu.wivrn;

/**
 * Whether a device-side take may open the passthrough cameras, and what to do
 * when it may not.
 *
 * Meta's Passthrough Camera Access is gated by a runtime permission,
 * {@code horizonos.permission.HEADSET_CAMERA}, which only exists from Horizon
 * OS v74. Meta's own pages disagree about whether plain
 * {@code android.permission.CAMERA} is also required -- the Camera2 page says
 * both are needed, the overview page says either will do -- and every Meta
 * sample requests both. So the take asks for both and treats either grant as
 * permission to try, which is the only reading that is correct under both
 * documents.
 *
 * Three situations have to be told apart and they need different answers:
 *
 * <ul>
 *   <li><b>granted</b> -- record.</li>
 *   <li><b>missing</b> -- ask once. The grant is permanent, so this happens on
 *       the first take of a fresh install and never again. It is a system
 *       dialog in front of a wearer who is in an immersive session, which is
 *       why it is asked once and not on every take.</li>
 *   <li><b>unsupported</b> -- the OS does not define the permission at all, so
 *       asking would show nothing and deny instantly. Say that instead of
 *       reporting a denial the wearer never saw.</li>
 * </ul>
 *
 * A take that was also asked for the microphone still runs without the cameras:
 * losing one source is not a reason to lose the other, and the take's status
 * names what is missing. A take that was asked for the cameras alone fails,
 * because a take with no sources is an empty bundle wearing a success.
 *
 * This class is pure policy: no Android types, no state, every decision a
 * function of its arguments.
 */
final class HypxrTakePermission
{
	enum State
	{
		/** The wearer has granted horizonos.permission.HEADSET_CAMERA. */
		GRANTED,
		/** The permission exists on this OS but has not been granted. */
		MISSING,
		/** This OS does not define the permission; PCA needs Horizon OS v74+. */
		UNSUPPORTED
	}

	enum Action
	{
		/** Open the cameras. */
		PROCEED,
		/** Show the runtime permission dialog, then decide again. */
		PROMPT,
		/** Run the take without the cameras. */
		WITHOUT_CAMERAS,
		/** Do not start a take at all. */
		FAIL
	}

	static final class Decision
	{
		final Action action;
		final String detail;

		Decision(Action action, String detail)
		{
			this.action = action;
			this.detail = detail;
		}

		@Override
		public String toString()
		{
			return action + (detail.isEmpty() ? "" : ": " + detail);
		}
	}

	static final String PERMISSION = "horizonos.permission.HEADSET_CAMERA";
	static final String ANDROID_CAMERA_PERMISSION = "android.permission.CAMERA";
	static final String[] PERMISSIONS = {ANDROID_CAMERA_PERMISSION, PERMISSION};

	private HypxrTakePermission()
	{
	}

	static Decision decide(boolean cameras, boolean mic, State state, boolean alreadyPrompted)
	{
		if (!cameras)
			return new Decision(Action.PROCEED, "");

		switch (state)
		{
			case GRANTED:
				return new Decision(Action.PROCEED, "");
			case UNSUPPORTED:
				return degrade(mic, "this Horizon OS does not define " + PERMISSION +
					"; passthrough camera access needs Horizon OS v74 or newer");
			case MISSING:
			default:
				if (!alreadyPrompted)
					return new Decision(Action.PROMPT, "waiting for the headset camera permission");
				return degrade(mic, PERMISSION + " was not granted");
		}
	}

	private static Decision degrade(boolean mic, String reason)
	{
		if (mic)
			return new Decision(Action.WITHOUT_CAMERAS, reason + "; recording the microphone only");
		return new Decision(Action.FAIL, reason);
	}
}
