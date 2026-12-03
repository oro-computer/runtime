#include "../app.hh"
#include "../color.hh"
#include "../crypto.hh"
#include "../runtime.hh"
#include "../javascript.hh"
#include "../ipc/bluetooth_routes.hh"

#include "../window.hh"

using namespace oro::runtime;
using oro::runtime::javascript::getEmitToRenderProcessJavaScript;
using oro::runtime::crypto::rand64;
using oro::runtime::color::Color;
using oro::runtime::app::App;

namespace oro::runtime::window {
  Window::Window (SharedPointer<bridge::Bridge> bridge, const Window::Options& options)
    : options(options),
      bridge(bridge),
      hotkey(this),
      dialog(this) {
    auto userConfig = options.userConfig;
    const auto attachment = android::JNIEnvironmentAttachment(this->bridge->context.getRuntime()->android.jvm);

    this->self = nullptr;
    this->index = this->options.index;
    this->size.width = options.width > 0 ? static_cast<int>(options.width) : 0;
    this->size.height = options.height > 0 ? static_cast<int>(options.height) : 0;
    this->hasPendingSize = this->size.width > 0 && this->size.height > 0;

    if (
      !options.backgroundColorLight.empty() ||
      !options.backgroundColorDark.empty()
    ) {
      auto useDarkMode = options.preferDarkTheme;

      if (options.followSystemTheme) {
        useDarkMode = CallClassMethodFromAndroidEnvironment(
          attachment.env,
          Boolean,
          this->bridge->context.android.activity,
          "isDarkMode",
          "()Z"
        );
      }

      auto backgroundColor = useDarkMode
        ? options.backgroundColorDark
        : options.backgroundColorLight;

      if (backgroundColor.empty()) {
        backgroundColor = useDarkMode
          ? options.backgroundColorLight
          : options.backgroundColorDark;
      }

      if (!backgroundColor.empty()) {
        this->backgroundColor = Color(backgroundColor);
        this->hasPendingBackgroundColor = true;
      }
    }

    this->bridge->configureNavigatorMounts();

    this->bridge->navigateHandler  = [this] (const auto url) {
      this->navigate(url);
    };

    this->bridge->evaluateJavaScriptHandler = [this] (const auto source) {
      this->eval(source);
    };

    this->bridge->client.preload = webview::Preload::compile({
      .features = options.features,
      .client = this->bridge->client,
      .index = options.index,
      .argv = options.argv,
      .userScript = options.userScript,
      .userConfig = options.userConfig,
      .conduit = {
        {"port", this->bridge->context.getRuntime()->services.conduit.port},
        {"hostname", this->bridge->context.getRuntime()->services.conduit.hostname},
        {"sharedKey", this->bridge->context.getRuntime()->services.conduit.sharedKey}
      }
    });

    // `activity.createWindow(index, shouldExitApplicationOnClose): Unit`
    CallVoidClassMethodFromAndroidEnvironment(
      attachment.env,
      this->bridge->context.android.activity,
      "createWindow",
      "(IZZ)V",
      options.index,
      options.shouldExitApplicationOnClose,
      options.headless
    );

    this->hotkey.init();
    this->bridge->init();
    this->bridge->configureSchemeHandlers({});
  }

  Window::~Window () {
    if (this->self) {
      const auto app = App::sharedApplication();
      const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
      attachment.env->DeleteGlobalRef(this->self);
      this->self = nullptr;
    }

    this->close();
  }

  ScreenSize Window::getScreenSize () {
    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.getWindowWidth(index): String`
    const auto width = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getScreenSizeWidth",
      "()I"
    );

    const auto height = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getScreenSizeHeight",
      "()I"
    );

    return ScreenSize {width, height};
  }

  void Window::about () {
    // XXX(@jwerle): not supported
    // TODO(@jwerle): figure out we'll go about making this possible
  }

  void Window::eval (const String& source, const EvalCallback callback) {
    const auto app = App::sharedApplication();
    if (!app || !app->runtime.android.activity) return;
    const auto managed = app->runtime.windowManager.getWindow(this->index);
    if (!managed || managed.get() != this) return;
    Lock lock(managed->mutex);
    if (this->self == nullptr) return;
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    const auto token = std::to_string(rand64());
    if (callback != nullptr) {
      this->evaluateJavaScriptCallbacks.insert_or_assign(token, callback);
    }

    const auto sourceValue = android::StringWrap(attachment.env, source).j_str();
    const auto tokenValue = android::StringWrap(attachment.env, token).j_str();
    // Bind queued work to this Java window, never a later occupant of its index.
    const auto scheduled = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      this->self,
      "evaluateJavaScript",
      "(Ljava/lang/String;Ljava/lang/String;)Z",
      sourceValue,
      tokenValue
    );
    attachment.env->DeleteLocalRef(sourceValue);
    attachment.env->DeleteLocalRef(tokenValue);
    if (attachment.env->ExceptionCheck() || !scheduled) {
      attachment.env->ExceptionClear();
      this->evaluateJavaScriptCallbacks.erase(token);
    }
  }

  void Window::show () {
    if (this->self == nullptr) return;
    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    // `activity.showWindow(index): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "showWindow",
      "(I)Z",
      this->index
    );
  }

  void Window::hide () {
    if (this->self == nullptr) return;
    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    // `activity.hideWindow(index): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "hideWindow",
      "(I)Z",
      this->index
    );

    JSON::Object json = JSON::Object::Entries {
      {"data", this->index}
    };
    this->eval(getEmitToRenderProcessJavaScript("windowhidden", json.str()));
  }

  void Window::kill () {
    return this->close(0);
  }

  void Window::exit (int code) {
    return this->close(code);
  }

  void Window::close (int code) {
    if (this->self == nullptr) return;
    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    for (auto window : app->runtime.windowManager.windows) {
      if (window == nullptr || window->index == this->index) {
        continue;
      }

      JSON::Object json = JSON::Object::Entries {
        {"data", this->index}
      };

      window->eval(getEmitToRenderProcessJavaScript("windowclosed", json.str()));
    }

    // `activity.closeWindow(index): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "closeWindow",
      "(I)Z",
      this->index
    );
  }

  void Window::minimize () {
    this->hide();
  }

  void Window::maximize () {
    this->show();
  }

  void Window::restore () {
    this->show();
  }

  void Window::navigate (const String& url) {
    if (this->self == nullptr) {
      this->pendingNavigationLocation = url;
      return;
    }

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    // `activity.navigateWindow(index, url): Boolean`
    const auto result = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "navigateWindow",
      "(ILjava/lang/String;)Z",
      this->index,
      android::StringWrap(attachment.env, url).j_str()
    );

    if (!result) {
      this->pendingNavigationLocation = url;
    }
  }

  const String Window::getTitle () const {
    if (this->self == nullptr) {
      return this->title;
    }

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.getWindowTitle(index): String`
    const auto titleString = (jstring) CallObjectClassMethodFromAndroidEnvironment(
      attachment.env,
      app->runtime.android.activity,
      "getWindowTitle",
      "(I)Ljava/lang/String;",
      this->index
    );

    return android::StringWrap(attachment.env, titleString).str();
  }

  void Window::setTitle (const String& title) {
    this->title = title;
    this->hasPendingTitle = true;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.setWindowTitle(index, url): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowTitle",
      "(ILjava/lang/String;)Z",
      this->index,
      android::StringWrap(attachment.env, title).j_str()
    );
  }

  Window::Size Window::getSize () {
    if (this->self == nullptr) {
      return this->size;
    }

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.getWindowWidth(index): String`
    const auto width = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getWindowWidth",
      "(I)I",
      this->index
    );

    const auto height = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getWindowHeight",
      "(I)I",
      this->index
    );
    this->size.width = width;
    this->size.height = height;
    return Size {width, height};
  }

  const Window::Size Window::getSize () const {
    if (this->self == nullptr) {
      return this->size;
    }

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.getWindowWidth(index): Int`
    const auto width = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getWindowWidth",
      "(I)I",
      this->index
    );

    // `activity.getWindowHeight(index): Int`
    const auto height = CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getWindowHeight",
      "(I)I",
      this->index
    );
    return Size {width, height};
  }

  void Window::setSize (int width, int height, int _) {
    this->size.width = width;
    this->size.height = height;
    this->hasPendingSize = width > 0 && height > 0;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.setWindowSize(index, width, height): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowSize",
      "(III)Z",
      this->index,
      width,
      height
    );
  }

  void Window::setPosition (float x, float y) {
    this->position.x = x;
    this->position.y = y;
    this->hasPendingPosition = true;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    // `activity.setWindowPosition(index, x, y): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowPosition",
      "(IFF)Z",
      this->index,
      x,
      y
    );
  }

  void Window::focus () {
    if (this->self == nullptr) return;
    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);

    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "focusWindow",
      "(I)Z",
      this->index
    );
  }

  void Window::blur () {
    this->hide();
  }

  void Window::setAlwaysOnTop (bool) {
    // Not supported on Android
  }

  bool Window::isAlwaysOnTop () {
    return false;
  }

  void Window::setContextMenu (const String&, const String&) {
    // XXX(@jwerle): not supported
  }

  void Window::closeContextMenu (const String&) {
    // XXX(@jwerle): not supported
  }

  void Window::closeContextMenu () {
    // XXX(@jwerle): not supported
  }

  void Window::setBackgroundColor (int r, int g, int b, float a) {
    const auto color = Color(r, g, b, a);
    this->backgroundColor = color;
    this->hasPendingBackgroundColor = true;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.setWindowBackgroundColor(index, color): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowBackgroundColor",
      "(IJ)Z",
      this->index,
      color.pack()
    );
  }

  void Window::setBackgroundColor (const String& rgba) {
    const auto color = Color(rgba);
    this->backgroundColor = color;
    this->hasPendingBackgroundColor = true;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.setWindowBackgroundColor(index, color): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowBackgroundColor",
      "(IJ)Z",
      this->index,
      color.pack()
    );
  }

  void Window::setBackgroundColor (const Color& color) {
    this->backgroundColor = color;
    this->hasPendingBackgroundColor = true;

    if (this->self == nullptr) return;

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.setWindowBackgroundColor(index, color): Boolean`
    CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Boolean,
      app->runtime.android.activity,
      "setWindowBackgroundColor",
      "(IJ)Z",
      this->index,
      color.pack()
    );
  }

  String Window::getBackgroundColor () {
    if (this->self == nullptr) {
      return this->backgroundColor.str();
    }

    const auto app = App::sharedApplication();
    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    // `activity.getWindowBackgroundColor(index): Int`
    const auto color = Color(CallClassMethodFromAndroidEnvironment(
      attachment.env,
      Int,
      app->runtime.android.activity,
      "getWindowBackgroundColor",
      "(I)I",
      this->index
    ));

    return color.str();
  }

  void Window::setSystemMenuItemEnabled (bool enabled, int barPos, int menuPos) {
    // XXX(@jwerle): not supported
  }

  void Window::setSystemMenu (const String& dsl) {
    // XXX(@jwerle): not supported
  }

  void Window::setMenu (const String& dsl, const bool& isTrayMenu) {
    // XXX(@jwerle): not supported
  }

  void Window::setTrayMenu (const String& dsl) {
    // XXX(@jwerle): not supported
  }

  void Window::showInspector () {
    // XXX(@jwerle): not supported
  }

  void Window::handleApplicationURL (const String& url) {
    JSON::Object json = JSON::Object::Entries {{
      "url", url
    }};

    this->bridge->emit("applicationurl", json.str());
  }
}

extern "C" {
  void ANDROID_EXTERNAL(window, Window, onMessage) (
    JNIEnv* env,
    jobject self,
    jint index,
    jstring messageString,
    jbyteArray byteArray
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      return ANDROID_THROW(env, "Missing 'App' in environment");
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      return ANDROID_THROW(env, "Invalid window index (%d) requested", index);
    }

    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    const auto message = android::StringWrap(attachment.env, messageString).str();
    const auto size = byteArray != nullptr ? attachment.env->GetArrayLength(byteArray) : 0;

    if (byteArray && size > 0) {
      auto bytes = std::make_shared<unsigned char[]>(size);
      attachment.env->GetByteArrayRegion(byteArray, 0, size, (jbyte*) bytes.get());
      window->bridge->route(message, bytes, size);
    } else {
      window->bridge->route(message, nullptr, 0);
    }
  }

  void ANDROID_EXTERNAL(window, Window, onReady) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      return ANDROID_THROW(env, "Missing 'App' in environment");
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      return ANDROID_THROW(env, "Invalid window index (%d) requested", index);
    }

    Lock lock(window->mutex);
    if (window->self) {
      env->DeleteGlobalRef(window->self);
    }
    window->self = env->NewGlobalRef(self);

    app->dispatch([window]() {
      if (window->hasPendingTitle) {
        window->setTitle(window->title);
      }

      if (window->hasPendingSize) {
        window->setSize(window->size.width, window->size.height);
      }

      if (window->hasPendingPosition) {
        window->setPosition(window->position.x, window->position.y);
      }

      if (window->hasPendingBackgroundColor) {
        window->setBackgroundColor(window->backgroundColor);
      }

      if (!window->getOptions().headless) {
        window->show();
      }
    });
  }

  void ANDROID_EXTERNAL(window, Window, onViewDestroyed) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();
    if (!app) {
      return;
    }

    const auto window = app->runtime.windowManager.getWindow(index);
    if (!window) {
      return;
    }

    Lock lock(window->mutex);
    if (window->self && env->IsSameObject(window->self, self)) {
      env->DeleteGlobalRef(window->self);
      window->self = nullptr;
      window->evaluateJavaScriptCallbacks.clear();
    }
  }

  void ANDROID_EXTERNAL(window, Window, onClose) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      return ANDROID_THROW(env, "Missing 'App' in environment");
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      return ANDROID_THROW(env, "Invalid window index (%d) requested", index);
    }

    app->runtime.windowManager.destroyWindow(index);
  }

  void ANDROID_EXTERNAL(window, Window, onEvaluateJavascriptResult) (
    JNIEnv* env,
    jobject self,
    jint index,
    jstring tokenString,
    jstring resultString
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      return;
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      // A WebView result can arrive after its native window has been destroyed.
      return;
    }

    const auto token = android::StringWrap(env, tokenString).str();
    const auto result = android::StringWrap(env, resultString).str();

    Lock lock(window->mutex);

    if (!window->self || !env->IsSameObject(window->self, self)) return;
    if (!window->evaluateJavaScriptCallbacks.contains(token)) {
      return;
    }

    const auto callback = window->evaluateJavaScriptCallbacks.at(token);
    window->evaluateJavaScriptCallbacks.erase(token);

    if (callback != nullptr) {
      if (result == "null" || result == "undefined") {
        callback(JSON::Null());
      } else if (result == "true") {
        callback(JSON::Boolean(true));
      } else if (result == "false") {
        callback(JSON::Boolean(false));
      } else {
        double number = 0.0f;

        try {
          number = std::stod(result);
        } catch (...) {
          callback(JSON::String(result));
          return;
        }

        callback(JSON::Number(number));
      }
    }
  }

  jstring ANDROID_EXTERNAL(window, Window, claimBluetoothFrame) (
    JNIEnv* env, jobject, jint index, jstring challenge, jstring origin, jboolean mainFrame, jobject reply
  ) {
    const auto app = App::sharedApplication();
    const auto window = app ? app->runtime.windowManager.getWindow(index) : nullptr;
    const auto key = android::StringWrap(env, challenge).str();
    JSON::Object response;
    if (window && window->bridge) {
      const auto jvm = app->runtime.android.jvm;
      const auto reference = env->NewGlobalRef(reply);
      if (!reference) return nullptr;
      std::shared_ptr<_jobject> channel(reference, [jvm](jobject object) {
        android::JNIEnvironmentAttachment attachment(jvm);
        if (auto env = attachment.env) {
          CallVoidClassMethodFromAndroidEnvironment(env, object, "close", "()V");
          env->DeleteGlobalRef(object);
        }
      });
      response = window->bridge->claimBluetoothFrame(key, android::StringWrap(env, origin).str(), mainFrame == JNI_TRUE,
        [channel, jvm](const String& message) {
          android::JNIEnvironmentAttachment attachment(jvm);
          if (auto env = attachment.env) {
            const auto value = android::StringWrap(env, message).j_str();
            CallVoidClassMethodFromAndroidEnvironment(env, channel.get(), "send", "(Ljava/lang/String;)V", value);
            env->DeleteLocalRef(value);
          }
        });
    }
    response.set("challenge", key);
    return android::StringWrap(env, response.str()).j_str();
  }

  jstring ANDROID_EXTERNAL(window, Window, requestBluetoothFrame) (
    JNIEnv* env, jobject, jint index, jstring token, jstring source, jstring body
  ) {
    const auto app = App::sharedApplication();
    const auto window = app ? app->runtime.windowManager.getWindow(index) : nullptr;
    const auto bridge = window ? window->bridge : nullptr;
    const auto capability = android::StringWrap(env, token).str();
    const auto document = bridge ? bridge->bluetoothDocumentForToken(capability) : 0;
    String id;
    try {
      const auto request = JSON::parse(android::StringWrap(env, body).str()).as<JSON::Object>();
      id = request.get("id").as<JSON::String>().value();
      const auto command = request.get("command").as<JSON::String>().value();
      if (!document || document == bridge->usbDocument.load() ||
          bridge->hardwareOrigin(document) != android::StringWrap(env, source).str() ||
          !ipc::isBluetoothDeviceRoute(command) || id.empty() || id.size() > 16 ||
          id.find_first_not_of("0123456789") != String::npos) throw std::invalid_argument("Invalid frame operation");
      String uri = "ipc://" + command + "?document=" + capability + "&index=" + std::to_string(index) +
        "&seq=B" + std::to_string(document) + "-" + id;
      const auto& params = request.get("params").as<JSON::Object>();
      for (const auto& [key, value] : params) {
        if (key == "document" || key == "index" || key == "seq") throw std::invalid_argument("Reserved parameter");
        uri += "&" + url::encodeURIComponent(key) + "=" + url::encodeURIComponent(value.as<JSON::String>().value());
      }
      const auto hex = request.get("bytes").as<JSON::String>().value();
      if (hex.size() > 1024 || hex.size() % 2 || hex.find_first_not_of("0123456789abcdef") != String::npos) {
        throw std::invalid_argument("Invalid Bluetooth value");
      }
      const auto bytes = bytes::decodeHexString(hex);
      SharedPointer<unsigned char[]> payload;
      if (!bytes.empty()) {
        payload.reset(new unsigned char[bytes.size()]);
        memcpy(payload.get(), bytes.data(), bytes.size());
      }
      const auto weak = bridge->weak_from_this();
      if (bridge->router.invoke(uri, payload, bytes.size(), [weak, document, id](ipc::Result result) {
        if (auto bridge = weak.lock()) {
          JSON::Object detail = JSON::Object::Entries{{"reply", id}, {"result", result.json()}};
          const auto& response = result.queuedResponse;
          if (response.body && response.length <= 512) {
            detail.set("bytes", bytes::encodeHexString(String(reinterpret_cast<const char*>(response.body.get()), response.length)));
          }
          bridge->emitToDocument(document, "bluetooth.frameresponse", detail);
        }
      })) return env->NewStringUTF("");
    } catch (const std::exception&) {}
    const JSON::Object failure = JSON::Object::Entries{{"id", std::to_string(document)}, {"reply", id}, {"error", true}};
    return android::StringWrap(env, failure.str()).j_str();
  }

  void ANDROID_EXTERNAL(window, Window, setUSBDocument) (
    JNIEnv* env, jobject self, jint index, jstring href
  ) {
    const auto app = App::sharedApplication();
    const auto window = app ? app->runtime.windowManager.getWindow(index) : nullptr;
    if (window && window->bridge) window->bridge->setUSBDocument(android::StringWrap(env, href).str());
  }

  jstring ANDROID_EXTERNAL(window, Window, getPendingNavigationLocation) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      ANDROID_THROW(env, "Missing 'App' in environment");
      return nullptr;
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      ANDROID_THROW(env, "Invalid window index (%d) requested", index);
      return nullptr;
    }

    const auto attachment = android::JNIEnvironmentAttachment(app->runtime.android.jvm);
    const auto pendingNavigationLocation = window->pendingNavigationLocation.empty()
      ? window->bridge->navigator.location.str()
      : window->pendingNavigationLocation;
    window->pendingNavigationLocation = "";
    return android::StringWrap(attachment.env, pendingNavigationLocation).j_str();
  }

  jstring ANDROID_EXTERNAL(window, Window, getBundleIdentifier) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      ANDROID_THROW(env, "Missing 'App' in environment");
      return nullptr;
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      ANDROID_THROW(env, "Invalid window index (%d) requested", index);
      return nullptr;
    }

    auto userConfig = window->getOptions().userConfig;
    return android::StringWrap(env, userConfig["meta_bundle_identifier"]).j_str();
  }

  jstring ANDROID_EXTERNAL(window, Window, getPreloadUserScript) (
    JNIEnv* env,
    jobject self,
    jint index
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      ANDROID_THROW(env, "Missing 'App' in environment");
      return nullptr;
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      ANDROID_THROW(env, "Invalid window index (%d) requested", index);
      return nullptr;
    }

    auto userConfig = window->getOptions().userConfig;
    auto preloadUserScriptSource = webview::Preload::compile({
      .features = webview::Preload::Options::Features {
        .useGlobalCommonJS = false,
        .useGlobalNodeJS = false,
        .useTestScript = false,
        .useHTMLMarkup = false,
        .useESM = false,
        .useGlobalArgs = true
      },
      .client = window->bridge->client,
      .index = window->getOptions().index,
      .argv = window->getOptions().argv,
      .userScript = window->getOptions().userScript,
      .userConfig = window->getOptions().userConfig,
      .conduit = {
        {"port", window->bridge->context.getRuntime()->services.conduit.port},
        {"hostname", window->bridge->context.getRuntime()->services.conduit.hostname},
        {"sharedKey", window->bridge->context.getRuntime()->services.conduit.sharedKey}
      }
    });

    return android::StringWrap(env, preloadUserScriptSource.compile()).j_str();
  }

  void ANDROID_EXTERNAL(window, Window, handleApplicationURL) (
    JNIEnv* env,
    jobject self,
    jint index,
    jstring urlString
  ) {
    const auto app = App::sharedApplication();

    if (!app) {
      return ANDROID_THROW(env, "Missing 'App' in environment");
    }

    const auto window = app->runtime.windowManager.getWindow(index);

    if (!window) {
      return ANDROID_THROW(env, "Invalid window index (%d) requested", index);
    }

    const auto url = android::StringWrap(env, urlString).str();
    window->handleApplicationURL(url);
  }
}
