package org.meumeu.wivrn;

import java.io.File;
import java.io.IOException;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

/**
 * The files one device-side take writes, and the identity that ties them
 * together.
 *
 * They live in the same directory the MediaProjection recorder writes to, and
 * they are named so that the host's existing transfer whitelist
 * (common/hypxr_recording_name.h) accepts them:
 *
 * <pre>
 *   hypxrtake-&lt;stamp&gt;-cameras.jsonl     per-frame camera record, header first
 *   hypxrtake-&lt;stamp&gt;-mic.wav           raw microphone PCM (written natively)
 *   hypxrtake-&lt;stamp&gt;-mic.json          its sidecar        (written natively)
 *   cameras/hypxrtake-&lt;stamp&gt;-camL.mp4  left passthrough camera
 *   cameras/hypxrtake-&lt;stamp&gt;-camR.mp4  right passthrough camera
 * </pre>
 *
 * Every one of them is written to a ".partial" name and renamed when it is
 * finished, which is the same signal the recorder already uses to tell the host
 * "this is still being written; do not pull it".
 */
final class HypxrTakeFiles
{
	static final String CAMERA_DIRECTORY = "cameras";
	static final String LEFT = "L";
	static final String RIGHT = "R";

	/** hypxrtake-YYYYMMDD-HHMMSS-mmm[-N]. The name every file of the take shares. */
	final String id;
	final File directory;
	final File cameraDirectory;
	final File cameraRecord;
	final File cameraRecordPartial;

	HypxrTakeFiles(File directory, Date now) throws IOException
	{
		this(directory, stem(directory, now));
	}

	HypxrTakeFiles(File directory, String id) throws IOException
	{
		if (!directory.isDirectory() && !directory.mkdirs())
			throw new IOException("Cannot create " + directory);
		this.id = id;
		this.directory = directory;
		this.cameraDirectory = new File(directory, CAMERA_DIRECTORY);
		this.cameraRecord = new File(directory, id + "-cameras.jsonl");
		this.cameraRecordPartial = new File(directory, id + "-cameras.jsonl.partial");
	}

	/**
	 * The stem, chosen so that no file of a previous take is ever overwritten.
	 * Two takes started inside the same millisecond, or a take started while a
	 * previous one's files are still on the headset, get a counter.
	 */
	static String stem(File directory, Date now)
	{
		String base = "hypxrtake-" + new SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.ROOT).format(now);
		String stem = base;
		int suffix = 1;
		while (taken(directory, stem))
			stem = base + "-" + suffix++;
		return stem;
	}

	private static boolean taken(File directory, String stem)
	{
		if (new File(directory, stem + "-cameras.jsonl").exists())
			return true;
		if (new File(directory, stem + "-cameras.jsonl.partial").exists())
			return true;
		if (new File(directory, stem + "-mic.wav").exists())
			return true;
		File cameras = new File(directory, CAMERA_DIRECTORY);
		return new File(cameras, stem + "-camL.mp4").exists() || new File(cameras, stem + "-camL.mp4.partial").exists();
	}

	File cameraVideo(String eye)
	{
		return new File(cameraDirectory, id + "-cam" + eye + ".mp4");
	}

	File cameraVideoPartial(String eye)
	{
		return new File(cameraDirectory, id + "-cam" + eye + ".mp4.partial");
	}

	/** The name the host must ask for to pull this camera's video. */
	String cameraVideoName(String eye)
	{
		return CAMERA_DIRECTORY + "/" + id + "-cam" + eye + ".mp4";
	}

	String cameraRecordName()
	{
		return id + "-cameras.jsonl";
	}

	void prepareCameraDirectory() throws IOException
	{
		if (!cameraDirectory.isDirectory() && !cameraDirectory.mkdirs())
			throw new IOException("Cannot create " + cameraDirectory);
	}

	static void finalizeFile(File partial, File completed) throws IOException
	{
		try
		{
			Files.move(partial.toPath(), completed.toPath(), StandardCopyOption.ATOMIC_MOVE);
		}
		catch (AtomicMoveNotSupportedException e)
		{
			Files.move(partial.toPath(), completed.toPath());
		}
	}
}
