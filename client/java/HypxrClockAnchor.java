package org.meumeu.wivrn;

/**
 * One reading of all three clocks a take has to reconcile, taken on the client
 * as close together as three system calls allow.
 *
 * This is the whole reason an offline composite is geometry rather than
 * guesswork. Three clocks are in play and no two of them are the same:
 *
 * <ul>
 *   <li><b>XrTime</b> -- what the WiVRn client stamps every packet it streams
 *       with, and therefore the timeline the host's recorded poses live on.
 *       The client derives it from CLOCK_MONOTONIC through
 *       {@code xrConvertTimespecTimeToTimeKHR}, which is a runtime call and not
 *       promised to be the identity.</li>
 *   <li><b>CLOCK_MONOTONIC</b> -- what Camera2 uses for its sensor timestamps
 *       when SENSOR_INFO_TIMESTAMP_SOURCE is UNKNOWN.</li>
 *   <li><b>CLOCK_BOOTTIME</b> -- what it uses when that value is REALTIME.
 *       It differs from CLOCK_MONOTONIC by however long the device has spent
 *       suspended, which on a headset that gets taken off is not a rounding
 *       error.</li>
 * </ul>
 *
 * So the take does not assume which domain the camera reports in. It records
 * the source the camera declares, records this anchor, and converts with it.
 * A take whose anchor could not be sampled writes raw device timestamps and
 * says so, rather than writing a converted number that is quietly wrong.
 */
final class HypxrClockAnchor
{
	static final String EXTRA_XR_TIME_NS = "hypxr-take-xr-time-ns";
	static final String EXTRA_MONOTONIC_NS = "hypxr-take-monotonic-ns";
	static final String EXTRA_BOOTTIME_NS = "hypxr-take-boottime-ns";

	static final HypxrClockAnchor NONE = new HypxrClockAnchor(0, 0, 0);

	final long xrTimeNs;
	final long monotonicNs;
	final long boottimeNs;

	HypxrClockAnchor(long xrTimeNs, long monotonicNs, long boottimeNs)
	{
		this.xrTimeNs = xrTimeNs;
		this.monotonicNs = monotonicNs;
		this.boottimeNs = boottimeNs;
	}

	boolean valid()
	{
		return xrTimeNs > 0 && monotonicNs > 0 && boottimeNs > 0;
	}

	/**
	 * The XrTime a device timestamp corresponds to, or null when the take
	 * cannot say.
	 *
	 * @param deviceNs the raw Camera2 sensor timestamp
	 * @param boottime true when SENSOR_INFO_TIMESTAMP_SOURCE said REALTIME, so
	 *                 the timestamp is on CLOCK_BOOTTIME rather than
	 *                 CLOCK_MONOTONIC
	 */
	Long toXrTimeNs(long deviceNs, boolean boottime)
	{
		if (!valid())
			return null;
		long reference = boottime ? boottimeNs : monotonicNs;
		return deviceNs - reference + xrTimeNs;
	}

	String render()
	{
		return "{\"xr_time_ns\":" + xrTimeNs +
			",\"monotonic_ns\":" + monotonicNs +
			",\"boottime_ns\":" + boottimeNs +
			",\"valid\":" + valid() + "}";
	}
}
