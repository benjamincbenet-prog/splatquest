// Quest 3 entry point: NativeActivity + OpenXR loader for Android.
#include <android_native_app_glue.h>

#include <string>

#include "app.h"
#include "log.h"

namespace {

struct Jni {
  JNIEnv* env;
  jobject activity;
};

bool isStorageManager(Jni j) {
  jclass envCls = j.env->FindClass("android/os/Environment");
  jmethodID m = j.env->GetStaticMethodID(envCls, "isExternalStorageManager", "()Z");
  if (!m) {
    j.env->ExceptionClear();
    return true;  // before Android 11 the manifest permission is enough
  }
  return j.env->CallStaticBooleanMethod(envCls, m);
}

// Opens the system "All files access" page for this app.
void requestStorageManager(Jni j) {
  JNIEnv* e = j.env;
  jclass actCls = e->GetObjectClass(j.activity);
  auto pkg = static_cast<jstring>(e->CallObjectMethod(j.activity, e->GetMethodID(actCls, "getPackageName", "()Ljava/lang/String;")));
  const char* p = e->GetStringUTFChars(pkg, nullptr);
  std::string uriStr = std::string("package:") + p;
  e->ReleaseStringUTFChars(pkg, p);
  jclass uriCls = e->FindClass("android/net/Uri");
  jobject uri = e->CallStaticObjectMethod(uriCls, e->GetStaticMethodID(uriCls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"),
                                          e->NewStringUTF(uriStr.c_str()));
  jclass intentCls = e->FindClass("android/content/Intent");
  jobject intent = e->NewObject(intentCls, e->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V"),
                                e->NewStringUTF("android.settings.MANAGE_APP_ALL_FILES_ACCESS_PERMISSION"), uri);
  e->CallVoidMethod(j.activity, e->GetMethodID(actCls, "startActivity", "(Landroid/content/Intent;)V"), intent);
  if (e->ExceptionCheck()) {
    e->ExceptionClear();
    LOGE("Couldn't open the all-files-access settings page");
  }
}

// `adb shell am start ... -e file /sdcard/Download/x.ply` opens a file on launch.
std::string intentExtra(Jni j, const char* key) {
  JNIEnv* e = j.env;
  jclass actCls = e->GetObjectClass(j.activity);
  jobject intent = e->CallObjectMethod(j.activity, e->GetMethodID(actCls, "getIntent", "()Landroid/content/Intent;"));
  if (!intent) return {};
  jclass intentCls = e->GetObjectClass(intent);
  auto s = static_cast<jstring>(e->CallObjectMethod(intent, e->GetMethodID(intentCls, "getStringExtra", "(Ljava/lang/String;)Ljava/lang/String;"),
                                                    e->NewStringUTF(key)));
  if (!s) return {};
  const char* c = e->GetStringUTFChars(s, nullptr);
  std::string out = c;
  e->ReleaseStringUTFChars(s, c);
  return out;
}

// RECORD_AUDIO is a runtime permission: ask if we don't have it (the prompt shows in VR).
bool ensureMic(Jni j) {
  JNIEnv* e = j.env;
  jclass actCls = e->GetObjectClass(j.activity);
  jstring perm = e->NewStringUTF("android.permission.RECORD_AUDIO");
  jint granted = e->CallIntMethod(j.activity, e->GetMethodID(actCls, "checkSelfPermission", "(Ljava/lang/String;)I"), perm);
  if (granted == 0) return true;
  jobjectArray arr = e->NewObjectArray(1, e->FindClass("java/lang/String"), perm);
  e->CallVoidMethod(j.activity, e->GetMethodID(actCls, "requestPermissions", "([Ljava/lang/String;I)V"), arr, 1);
  if (e->ExceptionCheck()) e->ExceptionClear();
  return false;
}

bool g_resumed = false;

void onCmd(android_app*, int32_t cmd) {
  if (cmd == APP_CMD_RESUME) g_resumed = true;
  if (cmd == APP_CMD_PAUSE) g_resumed = false;
}

}  // namespace

void android_main(android_app* app) {
  JNIEnv* env = nullptr;
  app->activity->vm->AttachCurrentThread(&env, nullptr);
  app->onAppCmd = onCmd;
  Jni jni{env, app->activity->clazz};

  PFN_xrInitializeLoaderKHR initLoader = nullptr;
  xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", reinterpret_cast<PFN_xrVoidFunction*>(&initLoader));
  XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
  li.applicationVM = app->activity->vm;
  li.applicationContext = app->activity->clazz;
  if (initLoader) initLoader(reinterpret_cast<XrLoaderInitInfoBaseHeaderKHR*>(&li));

  XrInstanceCreateInfoAndroidKHR aci{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
  aci.applicationVM = app->activity->vm;
  aci.applicationActivity = app->activity->clazz;

  PlatformHooks hooks;
  hooks.instanceNext = &aci;
  hooks.extensions = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME};
  hooks.splatDirs = {"/sdcard/Download/GaussianSplats", "/sdcard/Download", "/sdcard/Splats",
                     app->activity->externalDataPath ? app->activity->externalDataPath : ""};
  hooks.settingsPath = std::string(app->activity->internalDataPath) + "/settings.ini";
  hooks.openOnStart = intentExtra(jni, "file");
  hooks.joinOnStart = intentExtra(jni, "room");
  hooks.spawnBall = !intentExtra(jni, "ball").empty();
  hooks.spawnMirror = !intentExtra(jni, "mirror").empty();
  hooks.deviceName = "Quest";
  for (const char* k : {"budget", "resolution", "walk", "flip", "splatScale", "server", "foveation", "refresh", "maxRadius", "autoQuality", "name", "avatar", "eyeHeight", "showBody", "voice", "wear"}) {
    std::string v = intentExtra(jni, k);
    if (!v.empty()) hooks.overrides.push_back(std::string(k) + "=" + v);
  }
  hooks.poll = [app](bool block) {
    int events;
    android_poll_source* src;
    while (ALooper_pollOnce(block && !g_resumed ? 100 : 0, nullptr, &events, reinterpret_cast<void**>(&src)) >= 0) {
      if (src) src->process(app, src);
      if (app->destroyRequested) return false;
    }
    return !app->destroyRequested;
  };
  hooks.ensureStorage = [jni]() {
    if (isStorageManager(jni)) return true;
    requestStorageManager(jni);
    return false;
  };
  hooks.ensureMic = [jni]() { return ensureMic(jni); };
  if (!isStorageManager(jni)) LOGI("No all-files access yet; only the app's own folder is readable");

  try {
    App a(std::move(hooks));
    a.run();
  } catch (const std::exception& e) {
    LOGE("Fatal: %s", e.what());
  }
  ANativeActivity_finish(app->activity);
  // Let the activity wind down before the thread exits.
  while (!app->destroyRequested) {
    int events;
    android_poll_source* src;
    if (ALooper_pollOnce(100, nullptr, &events, reinterpret_cast<void**>(&src)) >= 0 && src) src->process(app, src);
  }
  app->activity->vm->DetachCurrentThread();
}
