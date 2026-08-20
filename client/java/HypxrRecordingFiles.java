package org.meumeu.wivrn;

import android.content.Context;
import android.os.Environment;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.StandardCopyOption;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.Locale;

final class HypxrRecordingFiles
{
	static final String DIRECTORY_NAME = "HypXRRecorder";

	final File partial;
	final File completed;
	final File metadata;

	// The single recorder output directory. Every recorder component -- the
	// capture service, the status writer and the host transfer -- must derive
	// its paths from here so that nothing serves files from anywhere else.
	static File directory(Context context)
	{
		File base = context.getExternalFilesDir(Environment.DIRECTORY_MOVIES);
		if (base == null)
			return null;
		return new File(base, DIRECTORY_NAME);
	}

	HypxrRecordingFiles(File directory, Date now) throws IOException
	{
		if (!directory.isDirectory() && !directory.mkdirs())
			throw new IOException("Cannot create " + directory);
		String base = "hypxr-" + new SimpleDateFormat("yyyyMMdd-HHmmss-SSS", Locale.ROOT).format(now);
		String stem = base;
		int suffix = 1;
		while (new File(directory, stem + ".mp4.partial").exists() || new File(directory, stem + ".mp4").exists())
			stem = base + "-" + suffix++;
		partial = new File(directory, stem + ".mp4.partial");
		completed = new File(directory, stem + ".mp4");
		metadata = new File(directory, stem + ".json");
	}

	void finalizeVideo() throws IOException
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
