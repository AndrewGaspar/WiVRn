package org.meumeu.wivrn;

final class HypxrCaptureGeometry
{
	final int width;
	final int height;

	private HypxrCaptureGeometry(int width, int height)
	{
		this.width = width;
		this.height = height;
	}

	static HypxrCaptureGeometry fitWidth(int sourceWidth, int sourceHeight, int maximumWidth)
	{
		if (sourceWidth <= 0 || sourceHeight <= 0 || maximumWidth <= 0)
			throw new IllegalArgumentException("capture dimensions must be positive");
		int width = Math.min(sourceWidth, maximumWidth) & ~1;
		int height = (int)Math.round((double)sourceHeight * width / sourceWidth) & ~1;
		if (width < 2 || height < 2)
			throw new IllegalArgumentException("capture dimensions are too small");
		return new HypxrCaptureGeometry(width, height);
	}
}
