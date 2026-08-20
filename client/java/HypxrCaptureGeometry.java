package org.meumeu.wivrn;

/**
 * The size of the virtual display the capture mirrors into.
 *
 * The source is whatever surface the system hands MediaProjection, which is not
 * ours to choose: Meta's capture properties reshape it, and a stereo capture is
 * a 2:1 side-by-side surface rather than the near-square single-eye view. The
 * rules are therefore about surviving any shape, not about a known one:
 *
 *  - preserve the source aspect ratio, because AUTO_MIRROR letterboxes into a
 *    virtual display whose aspect ratio does not match, and letterboxing costs
 *    pixels and lies about the framing;
 *  - never upscale, because a capture larger than its source only spends
 *    encoder time on interpolation;
 *  - stay inside what the encoder will accept, in both size and alignment,
 *    because MediaCodec.configure() throws rather than negotiating.
 */
final class HypxrCaptureGeometry
{
	final int width;
	final int height;

	private HypxrCaptureGeometry(int width, int height)
	{
		this.width = width;
		this.height = height;
	}

	/** Fit inside a width cap, with the two-pixel alignment every AVC encoder needs. */
	static HypxrCaptureGeometry fitWidth(int sourceWidth, int sourceHeight, int maximumWidth)
	{
		return fit(sourceWidth, sourceHeight, maximumWidth, 0, 2, 2);
	}

	/**
	 * Fit inside a width cap, an optional height cap (0 for none), and the
	 * encoder's alignment.
	 */
	static HypxrCaptureGeometry fit(int sourceWidth, int sourceHeight, int maximumWidth, int maximumHeight, int widthAlignment, int heightAlignment)
	{
		if (sourceWidth <= 0 || sourceHeight <= 0 || maximumWidth <= 0)
			throw new IllegalArgumentException("capture dimensions must be positive");
		if (widthAlignment <= 0 || heightAlignment <= 0)
			throw new IllegalArgumentException("capture alignment must be positive");

		int width = Math.min(sourceWidth, maximumWidth);
		int height = scale(sourceHeight, width, sourceWidth);
		if (maximumHeight > 0 && height > maximumHeight)
		{
			height = maximumHeight;
			width = Math.min(width, scale(sourceWidth, height, sourceHeight));
		}

		// Align down, never up: rounding up could exceed either cap. The height
		// follows the aligned width so the aspect ratio drifts by less than one
		// alignment step rather than by two.
		width = alignDown(width, widthAlignment);
		height = alignDown(scale(sourceHeight, width, sourceWidth), heightAlignment);
		if (maximumHeight > 0 && height > maximumHeight)
			height = alignDown(maximumHeight, heightAlignment);

		if (width < widthAlignment || height < heightAlignment)
			throw new IllegalArgumentException("capture dimensions are too small");
		return new HypxrCaptureGeometry(width, height);
	}

	private static int scale(int value, int numerator, int denominator)
	{
		return (int)Math.round((double)value * numerator / denominator);
	}

	private static int alignDown(int value, int alignment)
	{
		return value - (value % alignment);
	}

	@Override
	public String toString()
	{
		return width + "x" + height;
	}
}
