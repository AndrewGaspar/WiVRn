package org.meumeu.wivrn;

import java.util.List;
import java.util.Locale;

/**
 * The little bit of JSON the take writes, spelled out by hand.
 *
 * The recorder process must be able to write its records without depending on
 * anything the unit tests cannot run: {@code org.json} in {@code android.jar}
 * is a stub that returns defaults off-device, so a record built with it would
 * be untestable exactly where correctness matters. Values are emitted in a
 * fixed, locale-independent form so a byte comparison in a test means what it
 * looks like it means.
 */
final class HypxrJson
{
	private HypxrJson()
	{
	}

	static String string(String value)
	{
		return value == null ? "null" : "\"" + escape(value) + "\"";
	}

	static String escape(String input)
	{
		StringBuilder out = new StringBuilder(input.length() + 8);
		for (int i = 0; i < input.length(); i++)
		{
			char c = input.charAt(i);
			switch (c)
			{
				case '\\': out.append("\\\\"); break;
				case '"': out.append("\\\""); break;
				case '\n': out.append("\\n"); break;
				case '\r': out.append("\\r"); break;
				case '\t': out.append("\\t"); break;
				default:
					if (c < 0x20)
						out.append(String.format(Locale.ROOT, "\\u%04x", (int)c));
					else
						out.append(c);
			}
		}
		return out.toString();
	}

	/**
	 * A finite float, or JSON null. A NaN or an infinity is not JSON, and it is
	 * also not a calibration value: writing it as null says "the camera did not
	 * give us this" instead of producing a file no parser accepts.
	 */
	static String number(float value)
	{
		if (Float.isNaN(value) || Float.isInfinite(value))
			return "null";
		// Negative zero is legal JSON and reads as a mistake. An axis flip of a
		// zero component produces one on almost every take.
		if (value == 0.0f)
			return "0";
		return trim(String.format(Locale.ROOT, "%.9g", value));
	}

	private static String trim(String formatted)
	{
		if (formatted.indexOf('e') >= 0 || formatted.indexOf('E') >= 0 || formatted.indexOf('.') < 0)
			return formatted;
		int end = formatted.length();
		while (end > 1 && formatted.charAt(end - 1) == '0')
			--end;
		if (end > 1 && formatted.charAt(end - 1) == '.')
			--end;
		return formatted.substring(0, end);
	}

	static String floats(float[] values)
	{
		if (values == null)
			return "null";
		StringBuilder out = new StringBuilder();
		out.append('[');
		for (int i = 0; i < values.length; i++)
		{
			if (i > 0)
				out.append(',');
			out.append(number(values[i]));
		}
		return out.append(']').toString();
	}

	static String ints(int[] values)
	{
		if (values == null)
			return "null";
		StringBuilder out = new StringBuilder();
		out.append('[');
		for (int i = 0; i < values.length; i++)
		{
			if (i > 0)
				out.append(',');
			out.append(values[i]);
		}
		return out.append(']').toString();
	}

	static String strings(List<String> values)
	{
		if (values == null)
			return "null";
		StringBuilder out = new StringBuilder();
		out.append('[');
		for (int i = 0; i < values.size(); i++)
		{
			if (i > 0)
				out.append(',');
			out.append(string(values.get(i)));
		}
		return out.append(']').toString();
	}
}
