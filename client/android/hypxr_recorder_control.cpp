#include "hypxr_recorder_control.h"

#include "application.h"
#include "jnipp.h"

#include <android/native_activity.h>
#include <jni.h>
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
	if (!bundle_class || clear_exception(env))
		return std::nullopt;
	jmethodID get_string = env.GetMethodID(bundle_class, "getString", "(Ljava/lang/String;)Ljava/lang/String;");
	if (!get_string || clear_exception(env))
	{
		env.DeleteLocalRef(bundle_class);
		return std::nullopt;
	}
	jstring key_string = env.NewStringUTF(key);
	if (!key_string || clear_exception(env))
	{
		env.DeleteLocalRef(bundle_class);
		return std::nullopt;
	}
	auto value = static_cast<jstring>(env.CallObjectMethod(bundle, get_string, key_string));
	env.DeleteLocalRef(key_string);
	env.DeleteLocalRef(bundle_class);
	if (clear_exception(env) || !value)
		return std::nullopt;
	const char * chars = env.GetStringUTFChars(value, nullptr);
	if (!chars)
	{
		env.DeleteLocalRef(value);
		clear_exception(env);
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
	if (!bundle_class || clear_exception(env))
		return fallback;
	jmethodID get_int = env.GetMethodID(bundle_class, "getInt", "(Ljava/lang/String;I)I");
	if (!get_int || clear_exception(env))
	{
		env.DeleteLocalRef(bundle_class);
		return fallback;
	}
	jstring key_string = env.NewStringUTF(key);
	if (!key_string || clear_exception(env))
	{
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
	if (!activity_class || clear_exception(env))
		return false;
	jmethodID method = env.GetMethodID(activity_class, "hypxrRecorderControlEnabled", "()Z");
	if (!method || clear_exception(env))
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

from_headset::recorder_status hypxr_recorder_control::command(uint64_t request_id, recorder_command_kind command_kind)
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
	if (!activity_class || clear_exception(env))
	{
		result.detail = "Android activity class unavailable";
		return result;
	}
	jmethodID method = env.GetMethodID(activity_class, "hypxrRecorderCommand", "(I)Landroid/os/Bundle;");
	if (!method)
	{
		env.DeleteLocalRef(activity_class);
		clear_exception(env);
		result.detail = "recorder command method unavailable";
		return result;
	}

	jobject bundle = env.CallObjectMethod(act, method, static_cast<jint>(command_kind));
	env.DeleteLocalRef(activity_class);
	if (clear_exception(env) || !bundle)
	{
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
