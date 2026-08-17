#include "hypxr_recorder_control.h"

#include "application.h"
#include "jnipp.h"

#include <algorithm>
#include <android/native_activity.h>
#include <jni.h>
#include <limits>
#include <optional>
#include <string>

using namespace wivrn;

static bool clear_exception(JNIEnv & env)
{
	if (!env.ExceptionCheck())
		return false;
	env.ExceptionDescribe();
	env.ExceptionClear();
	return true;
}

static jobject activity()
{
	auto * app = application::native_app();
	if (!app || !app->activity)
		return nullptr;
	return app->activity->clazz;
}

static std::optional<std::string> bundle_string(JNIEnv & env, jobject bundle, const char * key)
{
	jclass bundle_class = env.GetObjectClass(bundle);
	const bool bundle_class_exception = clear_exception(env);
	if (bundle_class_exception || !bundle_class)
	{
		if (bundle_class)
			env.DeleteLocalRef(bundle_class);
		return std::nullopt;
	}
	jmethodID get_string = env.GetMethodID(bundle_class, "getString", "(Ljava/lang/String;)Ljava/lang/String;");
	if (clear_exception(env) || !get_string)
	{
		env.DeleteLocalRef(bundle_class);
		return std::nullopt;
	}
	jstring key_string = env.NewStringUTF(key);
	const bool key_exception = clear_exception(env);
	if (key_exception || !key_string)
	{
		if (key_string)
			env.DeleteLocalRef(key_string);
		env.DeleteLocalRef(bundle_class);
		return std::nullopt;
	}
	auto value = static_cast<jstring>(env.CallObjectMethod(bundle, get_string, key_string));
	env.DeleteLocalRef(key_string);
	env.DeleteLocalRef(bundle_class);
	const bool value_exception = clear_exception(env);
	if (value_exception || !value)
	{
		if (value)
			env.DeleteLocalRef(value);
		return std::nullopt;
	}
	const char * chars = env.GetStringUTFChars(value, nullptr);
	const bool chars_exception = clear_exception(env);
	if (chars_exception || !chars)
	{
		if (chars)
			env.ReleaseStringUTFChars(value, chars);
		env.DeleteLocalRef(value);
		return std::nullopt;
	}
	std::string result{chars};
	env.ReleaseStringUTFChars(value, chars);
	env.DeleteLocalRef(value);
	return result;
}

static int bundle_int(JNIEnv & env, jobject bundle, const char * key, int fallback)
{
	jclass bundle_class = env.GetObjectClass(bundle);
	const bool bundle_class_exception = clear_exception(env);
	if (bundle_class_exception || !bundle_class)
	{
		if (bundle_class)
			env.DeleteLocalRef(bundle_class);
		return fallback;
	}
	jmethodID get_int = env.GetMethodID(bundle_class, "getInt", "(Ljava/lang/String;I)I");
	if (clear_exception(env) || !get_int)
	{
		env.DeleteLocalRef(bundle_class);
		return fallback;
	}
	jstring key_string = env.NewStringUTF(key);
	const bool key_exception = clear_exception(env);
	if (key_exception || !key_string)
	{
		if (key_string)
			env.DeleteLocalRef(key_string);
		env.DeleteLocalRef(bundle_class);
		return fallback;
	}
	int result = env.CallIntMethod(bundle, get_int, key_string, fallback);
	env.DeleteLocalRef(key_string);
	env.DeleteLocalRef(bundle_class);
	if (clear_exception(env))
		return fallback;
	return result;
}

bool hypxr_recorder_control::supported()
{
	jobject act = activity();
	if (!act)
		return false;
	auto & env = jni::jni_thread::env();
	jclass activity_class = env.GetObjectClass(act);
	const bool activity_class_exception = clear_exception(env);
	if (activity_class_exception || !activity_class)
	{
		if (activity_class)
			env.DeleteLocalRef(activity_class);
		return false;
	}
	jmethodID method = env.GetMethodID(activity_class, "hypxrRecorderControlEnabled", "()Z");
	if (clear_exception(env) || !method)
	{
		env.DeleteLocalRef(activity_class);
		return false;
	}
	bool result = env.CallBooleanMethod(act, method);
	env.DeleteLocalRef(activity_class);
	if (clear_exception(env))
		return false;
	return result;
}

std::string hypxr_recorder_control::output_directory()
{
	jobject act = activity();
	if (!act)
		return {};
	auto & env = jni::jni_thread::env();
	jclass activity_class = env.GetObjectClass(act);
	const bool activity_class_exception = clear_exception(env);
	if (activity_class_exception || !activity_class)
	{
		if (activity_class)
			env.DeleteLocalRef(activity_class);
		return {};
	}
	jmethodID method = env.GetMethodID(activity_class, "hypxrRecorderDirectory", "()Ljava/lang/String;");
	if (clear_exception(env) || !method)
	{
		env.DeleteLocalRef(activity_class);
		return {};
	}
	auto value = static_cast<jstring>(env.CallObjectMethod(act, method));
	env.DeleteLocalRef(activity_class);
	const bool value_exception = clear_exception(env);
	if (value_exception || !value)
	{
		if (value)
			env.DeleteLocalRef(value);
		return {};
	}
	const char * chars = env.GetStringUTFChars(value, nullptr);
	const bool chars_exception = clear_exception(env);
	if (chars_exception || !chars)
	{
		if (chars)
			env.ReleaseStringUTFChars(value, chars);
		env.DeleteLocalRef(value);
		return {};
	}
	std::string result{chars};
	env.ReleaseStringUTFChars(value, chars);
	env.DeleteLocalRef(value);
	return result;
}

// The Java control surface takes ints. A request larger than an int can only
// come from a host asking for something absurd, and saturating here keeps that
// absurd value on the far side of the clamp instead of wrapping it into a
// small, plausible-looking one.
static jint to_java_int(uint32_t value)
{
	constexpr uint32_t maximum = uint32_t(std::numeric_limits<jint>::max());
	return jint(std::min(value, maximum));
}

from_headset::recorder_status hypxr_recorder_control::command(uint64_t request_id, recorder_command_kind command_kind, const recorder_capture_request & capture)
{
	from_headset::recorder_status result{
	        .request_id = request_id,
	        .result = recorder_result::internal_error,
	        .state = recorder_state::unavailable,
	        .detail = "Android recorder control failed",
	};
	if (!supported())
	{
		result.result = recorder_result::unsupported;
		result.detail = "recorder support is disabled in this APK";
		return result;
	}

	jobject act = activity();
	if (!act)
	{
		result.detail = "Android activity unavailable";
		return result;
	}

	auto & env = jni::jni_thread::env();
	jclass activity_class = env.GetObjectClass(act);
	const bool activity_class_exception = clear_exception(env);
	if (activity_class_exception || !activity_class)
	{
		if (activity_class)
			env.DeleteLocalRef(activity_class);
		result.detail = "Android activity class unavailable";
		return result;
	}
	jmethodID method = env.GetMethodID(activity_class, "hypxrRecorderCommand", "(IIII)Landroid/os/Bundle;");
	if (clear_exception(env) || !method)
	{
		env.DeleteLocalRef(activity_class);
		result.detail = "recorder command method unavailable";
		return result;
	}

	jobject bundle = env.CallObjectMethod(act, method, static_cast<jint>(command_kind),
	                                      to_java_int(capture.max_width_px),
	                                      to_java_int(capture.fps),
	                                      to_java_int(capture.bitrate_bps));
	env.DeleteLocalRef(activity_class);
	const bool bundle_exception = clear_exception(env);
	if (bundle_exception || !bundle)
	{
		if (bundle)
			env.DeleteLocalRef(bundle);
		result.detail = "recorder command IPC failed";
		return result;
	}

	const int result_code = bundle_int(env, bundle, "result", int(recorder_result::internal_error));
	const int state_code = bundle_int(env, bundle, "state", int(recorder_state::unavailable));
	result.result = result_code >= int(recorder_result::ok) && result_code <= int(recorder_result::internal_error) ? recorder_result(result_code) : recorder_result::internal_error;
	result.state = state_code >= int(recorder_state::unavailable) && state_code <= int(recorder_state::stopping) ? recorder_state(state_code) : recorder_state::unavailable;
	result.detail = bundle_string(env, bundle, "detail").value_or("recorder returned no detail");
	result.output = bundle_string(env, bundle, "output");
	env.DeleteLocalRef(bundle);
	return result;
}
