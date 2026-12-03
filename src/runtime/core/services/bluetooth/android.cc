#if defined(__ANDROID__)
#include "../../../platform/android/environment.hh"
#include "../../../runtime.hh"
#include "../../../app.hh"
#include "../../../bytes.hh"
#include "../../../debug.hh"
#include "../../../string.hh"
#include "../../../http.hh"
#include "../bluetooth.hh"
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <tuple>
#include <thread>
#include <chrono>
#include <cstring>

extern "C" void oro_bluetooth_android_link_callbacks();

using oro::runtime::String;
using oro::runtime::Vector;
using oro::runtime::Map;
using oro::runtime::core::services::Bluetooth;
using oro::runtime::android::JNIEnvironmentAttachment;
namespace JSON = oro::runtime::JSON;
namespace bytes = oro::runtime::bytes;
namespace http = oro::runtime::http;

namespace {
  class AndroidBackend;
  static AndroidBackend* g_backend = nullptr;
  static std::recursive_mutex backendMutex;

  struct AndroidBackend final : public Bluetooth::Backend {
    Bluetooth& svc;
    bool scanning = false;
    std::set<String> watched;
    struct AttributeOperation { uint64_t token; String seq; Bluetooth::Callback cb; };
    Map<String, AttributeOperation> pendingAttributes;
    uint64_t scanTimer = 0;
    String permissionKey;
    std::function<void(bool)> permissionResult;
    jclass bleClass (JNIEnv* env) const {
      return static_cast<jclass>(CallObjectClassMethodFromAndroidEnvironment(env, svc.context.getRuntime()->android.activity,
        "getBluetoothClass", "()Ljava/lang/Class;"));
    }
    std::string pendingSeq;
    oro::runtime::core::Service::Callback pendingCb = nullptr;
    Bluetooth::ParsedRequestDeviceOptions requestFilters;
    // Pending GATT connect callbacks by device id
    std::unordered_map<std::string, std::pair<std::string, oro::runtime::core::Service::Callback>> pendingConnect;
    struct PendingServicesEntry {
      std::string seq;
      oro::runtime::core::Service::Callback cb;
      std::string filter;
      bool hasFilter = false;
    };
    std::unordered_map<std::string, PendingServicesEntry> pendingServices;
    std::unordered_map<std::string, std::pair<std::string, oro::runtime::core::Service::Callback>> pendingChars;
    std::unordered_map<std::string, std::pair<std::string, oro::runtime::core::Service::Callback>> pendingRead;
    std::unordered_map<std::string, std::pair<std::string, oro::runtime::core::Service::Callback>> pendingWrite;

    decltype(pendingWrite) pendingNotify;

   public:
    AndroidBackend(Bluetooth& service) : svc(service) {
      oro_bluetooth_android_link_callbacks();
      std::lock_guard lock(backendMutex);
      g_backend = this;
    }
    ~AndroidBackend() override {
      if (!availabilityObservers.empty()) setAvailabilityEventsEnabled(false);
      std::lock_guard lock(backendMutex);
      g_backend = nullptr;
    }

    bool setAvailabilityEventsEnabled (bool enable) override {
      const auto& rt = *svc.context.getRuntime();
      JNIEnvironmentAttachment attachment(rt.android.jvm);
      auto* env = attachment.env;
      if (!env || !rt.android.activity) return false;
      const auto cls = bleClass(env);
      bool registered = false;
      if (cls) {
        const auto method = env->GetStaticMethodID(cls, "observeAdapter", "(Landroid/content/Context;Z)Z");
        if (method) registered = env->CallStaticBooleanMethod(cls, method, rt.android.activity, static_cast<jboolean>(enable));
        env->DeleteLocalRef(cls);
      }
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return false;
      }
      return registered;
    }

    void onDeviceFound(
      const std::string& id,
      const std::string& name,
      int rssi,
      const std::vector<std::string>& servicesVec,
      const std::vector<std::pair<uint16_t, std::vector<uint8_t>>>& manufacturerVec,
      const Map<String, Vector<uint8_t>>& serviceData, int txPower, int appearance
    ) {
      if (!scanning && !watched.contains(id)) return;

      Vector<String> services; services.reserve(servicesVec.size());
      for (const auto& s : servicesVec) {
        services.push_back(Bluetooth::normalizeUUID(String(s.c_str())));
      }

      Map<uint16_t, Vector<uint8_t>> manufacturerData;
      for (const auto& entry : manufacturerVec) {
        Vector<uint8_t> bytesVec;
        bytesVec.reserve(entry.second.size());
        for (auto b : entry.second) {
          bytesVec.push_back(b);
        }
        manufacturerData[entry.first] = std::move(bytesVec);
      }
      if (watched.contains(id)) {
        Bluetooth::Advertisement packet{id, name, services, manufacturerData, serviceData, rssi};
        if (txPower >= -127 && txPower <= 127) packet.txPower = txPower;
        if (appearance >= 0) packet.appearance = appearance;
        svc.advertisement(packet);
      }
      if (!scanning || !Bluetooth::anyFilterMatches(requestFilters, String(name.c_str()), services, manufacturerData, serviceData)) {
        return;
      }

      svc.discovered(pendingSeq, {id, name, services, manufacturerData, serviceData});
    }

    void getAvailability(const std::string& seq, const oro::runtime::core::Service::Callback cb) const override {
      const auto& rt = *svc.context.getRuntime();
      const bool allowed = rt.hasPermission("bluetooth");
      bool enabled = false;
      JNIEnvironmentAttachment attachment(rt.android.jvm);
      if (attachment.env) {
        // android.bluetooth.BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
        jclass cls = attachment.env->FindClass("android/bluetooth/BluetoothAdapter");
        if (cls) {
          jmethodID midGet = attachment.env->GetStaticMethodID(cls, "getDefaultAdapter", "()Landroid/bluetooth/BluetoothAdapter;");
          jobject adapter = (jobject) attachment.env->CallStaticObjectMethod(cls, midGet);
          if (adapter) {
            jmethodID midEnabled = attachment.env->GetMethodID(cls, "isEnabled", "()Z");
            enabled = attachment.env->CallBooleanMethod(adapter, midEnabled);
            attachment.env->DeleteLocalRef(adapter);
          }
          attachment.env->DeleteLocalRef(cls);
        }
      }
      if (attachment.env && attachment.env->ExceptionCheck()) {
        attachment.env->ExceptionClear();
        enabled = false;
      }
      cb(seq, JSON::Object::Entries{{"data", JSON::Object::Entries{{"available", allowed && enabled}}}}, {});
    }

    void requestDevice(const std::string& seq, const JSON::Any& options, const oro::runtime::core::Service::Callback cb) override {
      auto matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::All;
      if (const auto runtime = svc.context.getRuntime()) {
        const auto& cfg = runtime->userConfig;
        if (cfg.contains("web_bluetooth_services_match")) {
          const auto mode = oro::runtime::string::toLowerCase(cfg.at("web_bluetooth_services_match"));
          if (mode == "any") {
            matchMode = Bluetooth::ParsedRequestDeviceOptions::ServiceMatchMode::Any;
          }
        }
      }

      JSON::Object error;
      Bluetooth::ParsedRequestDeviceOptions parsed;
      if (!Bluetooth::parseRequestDeviceOptions(options, parsed, &error, matchMode)) {
        cb(seq, JSON::Object::Entries {{"err", error}}, oro::runtime::QueuedResponse{});
        return;
      }

      requestFilters = std::move(parsed);

      const auto runtimePtr = svc.context.getRuntime();
      if (!runtimePtr) {
        cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "Runtime unavailable"}}}}, oro::runtime::QueuedResponse{});
        return;
      }

      const auto& rt = *runtimePtr;
      auto attachment = JNIEnvironmentAttachment(rt.android.jvm);
      if (!attachment.env) {
        cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}}, oro::runtime::QueuedResponse{});
        return;
      }

      {
        std::vector<std::string> requiredPermissions = rt.android.buildInformation.sdk >= 31 ? std::vector<std::string>{
          "android.permission.BLUETOOTH_SCAN",
          "android.permission.BLUETOOTH_CONNECT"
        } : std::vector<std::string>{"android.permission.ACCESS_FINE_LOCATION"};
        std::vector<std::string> missingPermissions;

        for (const auto& perm : requiredPermissions) {
          jstring permString = oro::runtime::android::StringWrap(attachment.env, perm).j_str();
          const auto granted = CallClassMethodFromAndroidEnvironment(
            attachment.env,
            Boolean,
            rt.android.activity,
            "checkPermission",
            "(Ljava/lang/String;)Z",
            permString
          );
          attachment.env->DeleteLocalRef(permString);
          if (!granted) {
            missingPermissions.push_back(perm);
          }
        }

        if (!missingPermissions.empty()) {
          jclass stringClass = attachment.env->FindClass("java/lang/String");
          jobjectArray permissionsArray = attachment.env->NewObjectArray(
            (jsize) missingPermissions.size(),
            stringClass,
            nullptr
          );
          for (jsize i = 0; i < (jsize) missingPermissions.size(); ++i) {
            jstring permString = oro::runtime::android::StringWrap(attachment.env, missingPermissions[i]).j_str();
            attachment.env->SetObjectArrayElement(permissionsArray, i, permString);
            attachment.env->DeleteLocalRef(permString);
          }

          permissionKey = seq;
          permissionResult = [this, seq, options, cb](bool allowed) {
            if (allowed) return requestDevice(seq, options, cb);
            cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
              {"type", "NotAllowedError"}, {"message", "Bluetooth permission denied"}
            }}}, {});
          };
          const auto key = attachment.env->NewStringUTF(seq.c_str());
          CallVoidClassMethodFromAndroidEnvironment(attachment.env, rt.android.activity,
            "requestBluetoothPermissions", "([Ljava/lang/String;Ljava/lang/String;)V", permissionsArray, key);
          attachment.env->DeleteLocalRef(key);
          attachment.env->DeleteLocalRef(permissionsArray);
          attachment.env->DeleteLocalRef(stringClass);
          return;
        }
      }

      int timeoutMs = requestFilters.timeoutMs;
      if (timeoutMs <= 0) {
        if (auto runtime = svc.context.getRuntime()) {
          const auto& cfg = runtime->userConfig;
          if (cfg.contains("web_bluetooth_timeout_ms")) {
            try { timeoutMs = std::stoi(cfg.at("web_bluetooth_timeout_ms")); }
            catch (...) { timeoutMs = -1; }
          }
        }
      }
      if (timeoutMs <= 0) timeoutMs = 15000;

      // Build services array from filters (union of advertised services)
      jobjectArray jServices = nullptr;
      std::unordered_set<std::string> serviceSet;
      for (const auto& filter : requestFilters.filters) {
        for (const auto& s : filter.services) {
          serviceSet.insert(std::string(s.c_str()));
        }
      }
      if (!serviceSet.empty() && std::all_of(requestFilters.filters.begin(), requestFilters.filters.end(),
          [](const auto& filter) { return !filter.services.empty(); })) {
        jclass jstr = attachment.env->FindClass("java/lang/String");
        jServices = attachment.env->NewObjectArray((jsize) serviceSet.size(), jstr, nullptr);
        jsize index = 0;
        for (const auto& svcId : serviceSet) {
          jstring js = oro::runtime::android::StringWrap(attachment.env, svcId).j_str();
          attachment.env->SetObjectArrayElement(jServices, index++, js);
          attachment.env->DeleteLocalRef(js);
        }
        attachment.env->DeleteLocalRef(jstr);
      }

	      // BLE.startScan(context, services[])
	      jclass cls = bleClass(attachment.env);
	      if (!cls) {
	        cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}}, oro::runtime::QueuedResponse{});
	        return;
	      }
	      jmethodID mid = attachment.env->GetStaticMethodID(cls, "startScan", "(Landroid/content/Context;[Ljava/lang/String;)V");
	      if (!mid) {
	        attachment.env->DeleteLocalRef(cls);
	        cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.startScan missing"}}}}, oro::runtime::QueuedResponse{});
	        return;
	      }
      attachment.env->CallStaticVoidMethod(cls, mid, rt.android.activity, jServices);
      if (jServices) attachment.env->DeleteLocalRef(jServices);
      attachment.env->DeleteLocalRef(cls);

      scanning = true; pendingSeq = seq; pendingCb = cb;
      svc.chooserStarted(seq);

      scanTimer = svc.services.timers.setTimeout(timeoutMs, [this, seq] {
          if (!scanning || pendingSeq != seq) return;
          scanning = false;
          JSON::Object err = JSON::Object::Entries{{"type", "NotFoundError"}, {"message", "Bluetooth discovery timed out"}};
          if (!pendingSeq.empty() && pendingCb) {
            pendingCb(pendingSeq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
            pendingSeq.clear(); pendingCb = nullptr;
          }
          auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
          if (attachment.env) {
            jclass c = bleClass(attachment.env);
            if (c) {
              jmethodID m = attachment.env->GetStaticMethodID(c, "stopScan", "(Landroid/content/Context;)V");
              if (m) attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity);
              attachment.env->DeleteLocalRef(c);
            }
          }
      });
    }

    void gattConnect(const std::string& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
      // Call into Kotlin BLE.connect(context, address)
	      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
	      if (!attachment.env) {
	        JSON::Object json = JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}};
	        return cb(seq, json, oro::runtime::QueuedResponse{});
	      }
	      jclass c = bleClass(attachment.env);
	      if (!c) {
	        JSON::Object json = JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}};
	        return cb(seq, json, oro::runtime::QueuedResponse{});
	      }
	      jmethodID m = attachment.env->GetStaticMethodID(c, "connect", "(Landroid/content/Context;Ljava/lang/String;)V");
	      if (!m) {
	        attachment.env->DeleteLocalRef(c);
	        JSON::Object json = JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.connect missing"}}}};
	        return cb(seq, json, oro::runtime::QueuedResponse{});
	      }
      jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
      pendingConnect[deviceId] = { seq, cb };
      attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity, jAddr);
      attachment.env->DeleteLocalRef(jAddr);
      attachment.env->DeleteLocalRef(c);
    }
    void gattDisconnect(const std::string& seq, const Bluetooth::DeviceID& deviceId, const oro::runtime::core::Service::Callback cb) override {
      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
      if (attachment.env) {
        jclass c = bleClass(attachment.env);
        if (c) {
          jmethodID m = attachment.env->GetStaticMethodID(c, "disconnect", "(Landroid/content/Context;Ljava/lang/String;)V");
          if (m) {
            jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
            attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity, jAddr);
            attachment.env->DeleteLocalRef(jAddr);
          }
          attachment.env->DeleteLocalRef(c);
        }
      }
      JSON::Object json = JSON::Object::Entries {{"data", JSON::Object {}}};
      cb(seq, json, oro::runtime::QueuedResponse{});
    }
    void gattGetPrimaryServices(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& serviceFilter, const oro::runtime::core::Service::Callback cb) override {
	      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
	      if (!attachment.env) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jclass c = bleClass(attachment.env);
	      if (!c) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jmethodID mGet = attachment.env->GetStaticMethodID(c, "getServices", "(Landroid/content/Context;Ljava/lang/String;)[Ljava/lang/String;");
	      jmethodID mDisc = attachment.env->GetStaticMethodID(c, "discoverServices", "(Landroid/content/Context;Ljava/lang/String;)V");
	      if (!mGet || !mDisc) { attachment.env->DeleteLocalRef(c); cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.getServices/discoverServices missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
      const bool hasFilter = !serviceFilter.empty();
      String normalizedFilterString;
      if (hasFilter) {
        normalizedFilterString = Bluetooth::normalizeUUID(String(serviceFilter.c_str()));
      }
      jobjectArray arr = (jobjectArray) attachment.env->CallStaticObjectMethod(c, mGet, svc.context.getRuntime()->android.activity, jAddr);
      if (arr) {
        // marshal array
        size_t n = (size_t) attachment.env->GetArrayLength(arr);
        JSON::Array out;
        for (size_t i = 0; i < n; ++i) {
          jstring js = (jstring) attachment.env->GetObjectArrayElement(arr, (jsize) i);
          const char* s = js ? attachment.env->GetStringUTFChars(js, nullptr) : "";
          String id = s ? s : "";
          if (!hasFilter || Bluetooth::attributeUUID(id) == normalizedFilterString) {
            out.push(id);
          }
          if (js) attachment.env->ReleaseStringUTFChars(js, s);
          if (js) attachment.env->DeleteLocalRef(js);
        }
	        if (hasFilter && out.size() == 0) {
	          JSON::Object err = JSON::Object::Entries {{"type", "NotFoundError"}, {"message", "Service not found"}};
	          attachment.env->DeleteLocalRef(arr);
	          attachment.env->DeleteLocalRef(jAddr);
	          attachment.env->DeleteLocalRef(c);
	          cb(seq, JSON::Object::Entries {{"err", err}}, oro::runtime::QueuedResponse{});
	          return;
	        }
	        JSON::Object json = JSON::Object::Entries {{"data", JSON::Object::Entries {{"services", out}}}};
        attachment.env->DeleteLocalRef(arr);
        attachment.env->DeleteLocalRef(jAddr);
        attachment.env->DeleteLocalRef(c);
        cb(seq, json, oro::runtime::QueuedResponse{});
        return;
      }
      // No cached services yet; trigger discovery and respond later
      PendingServicesEntry entry;
      entry.seq = seq;
      entry.cb = cb;
      if (hasFilter) {
        entry.filter = std::string(normalizedFilterString.c_str());
        entry.hasFilter = true;
      }
      pendingServices[deviceId] = std::move(entry);
      attachment.env->CallStaticVoidMethod(c, mDisc, svc.context.getRuntime()->android.activity, jAddr);
      attachment.env->DeleteLocalRef(jAddr);
      attachment.env->DeleteLocalRef(c);
    }
    void serviceGetCharacteristics(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& service, const std::string&, const oro::runtime::core::Service::Callback cb) override {
	      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
	      if (!attachment.env) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jclass c = bleClass(attachment.env);
	      if (!c) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jmethodID mGet = attachment.env->GetStaticMethodID(c, "getCharacteristics", "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)[Ljava/lang/String;");
      jmethodID mGetFlags = attachment.env->GetStaticMethodID(c, "getCharacteristicPropertiesFlags", "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)[I");
	      jmethodID mReq = attachment.env->GetStaticMethodID(c, "requestCharacteristics", "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)V");
	      if (!mGet || !mReq) { attachment.env->DeleteLocalRef(c); cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.get/requestCharacteristics missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
      jstring jSvc = oro::runtime::android::StringWrap(attachment.env, service).j_str();
      jobjectArray arr = (jobjectArray) attachment.env->CallStaticObjectMethod(c, mGet, svc.context.getRuntime()->android.activity, jAddr, jSvc);
      if (arr) {
        size_t n = (size_t) attachment.env->GetArrayLength(arr);
        JSON::Array out;
        // optional flags, aligned with order if available
        std::vector<int> flags;
        if (mGetFlags) {
          jintArray jFlags = (jintArray) attachment.env->CallStaticObjectMethod(c, mGetFlags, svc.context.getRuntime()->android.activity, jAddr, jSvc);
          if (jFlags) {
            jsize fn = attachment.env->GetArrayLength(jFlags);
            flags.resize((size_t) fn);
            attachment.env->GetIntArrayRegion(jFlags, 0, fn, flags.data());
            attachment.env->DeleteLocalRef(jFlags);
          }
        }
        JSON::Object propsMap;
        for (size_t i = 0; i < n; ++i) {
          jstring js = (jstring) attachment.env->GetObjectArrayElement(arr, (jsize) i);
          const char* s = js ? attachment.env->GetStringUTFChars(js, nullptr) : "";
          out.push(String(s ? s : ""));
          if (!flags.empty() && i < flags.size()) {
            int p = flags[i];
            // Android BluetoothGattCharacteristic property bit masks
            const int PROP_BROADCAST = 0x01;
            const int PROP_READ = 0x02;
            const int PROP_WRITE_NO_RESP = 0x04;
            const int PROP_WRITE = 0x08;
            const int PROP_NOTIFY = 0x10;
            const int PROP_INDICATE = 0x20;
            const int PROP_SIGNED_WRITE = 0x40;
            const int PROP_EXTENDED = 0x80;
            JSON::Object props = JSON::Object::Entries {{
              {"broadcast", (bool) (p & PROP_BROADCAST)},
              {"read", (bool) (p & PROP_READ)},
              {"writeWithoutResponse", (bool) (p & PROP_WRITE_NO_RESP)},
              {"write", (bool) (p & PROP_WRITE)},
              {"notify", (bool) (p & PROP_NOTIFY)},
              {"indicate", (bool) (p & PROP_INDICATE)},
              {"authenticatedSignedWrites", (bool) (p & PROP_SIGNED_WRITE)},
              {"reliableWrite", false},
              {"writableAuxiliaries", (bool) (p & PROP_EXTENDED)}
            }};
            propsMap.set(String(s ? s : ""), props);
          }
          if (js) attachment.env->ReleaseStringUTFChars(js, s);
          if (js) attachment.env->DeleteLocalRef(js);
        }
        JSON::Object json = JSON::Object::Entries {{"data", JSON::Object::Entries {{"characteristics", out}, {"propertiesByCharacteristic", propsMap}}}};
        attachment.env->DeleteLocalRef(arr);
        attachment.env->DeleteLocalRef(jAddr);
        attachment.env->DeleteLocalRef(jSvc);
        attachment.env->DeleteLocalRef(c);
        cb(seq, json, oro::runtime::QueuedResponse{});
        return;
      }
      // Not ready, request and pend
      const std::string key = deviceId + "|" + service;
      pendingChars[key] = { seq, cb };
      attachment.env->CallStaticVoidMethod(c, mReq, svc.context.getRuntime()->android.activity, jAddr, jSvc);
      attachment.env->DeleteLocalRef(jAddr);
      attachment.env->DeleteLocalRef(jSvc);
      attachment.env->DeleteLocalRef(c);
    }
    void characteristicReadValue(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& service, const std::string& characteristic, const oro::runtime::core::Service::Callback cb) override {
	      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
	      if (!attachment.env) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jclass c = bleClass(attachment.env);
	      if (!c) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jmethodID m = attachment.env->GetStaticMethodID(c, "readCharacteristic", "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
	      if (!m) { attachment.env->DeleteLocalRef(c); cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.readCharacteristic missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
      jstring jSvc = oro::runtime::android::StringWrap(attachment.env, service).j_str();
      jstring jChr = oro::runtime::android::StringWrap(attachment.env, characteristic).j_str();
      const std::string key = deviceId + "|" + service + "|" + characteristic;
      pendingRead[key] = { seq, cb };
      attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity, jAddr, jSvc, jChr);
      attachment.env->DeleteLocalRef(jAddr);
      attachment.env->DeleteLocalRef(jSvc);
      attachment.env->DeleteLocalRef(jChr);
      attachment.env->DeleteLocalRef(c);
    }
    void characteristicWriteValue(const std::string& seq, const Bluetooth::DeviceID& deviceId, const std::string& service, const std::string& characteristic, const bytes::Buffer& value, bool withoutResponse, const oro::runtime::core::Service::Callback cb) override {
	      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
	      if (!attachment.env) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "InternalError"}, {"message", "JNI env unavailable"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jclass c = bleClass(attachment.env);
	      if (!c) { cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE class missing"}}}}, oro::runtime::QueuedResponse{}); return; }
	      jmethodID m = attachment.env->GetStaticMethodID(c, "writeCharacteristic", "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[BZ)V");
	      if (!m) { attachment.env->DeleteLocalRef(c); cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "NotSupportedError"}, {"message", "BLE.writeCharacteristic missing"}}}}, oro::runtime::QueuedResponse{}); return; }
      jstring jAddr = oro::runtime::android::StringWrap(attachment.env, deviceId).j_str();
      jstring jSvc = oro::runtime::android::StringWrap(attachment.env, service).j_str();
      jstring jChr = oro::runtime::android::StringWrap(attachment.env, characteristic).j_str();
      jbyteArray jValue = attachment.env->NewByteArray((jsize) value.size());
      if (jValue && value.size() > 0) attachment.env->SetByteArrayRegion(jValue, 0, (jsize) value.size(), reinterpret_cast<const jbyte*>(value.data()));
      const std::string key = deviceId + "|" + service + "|" + characteristic;
      pendingWrite[key] = { seq, cb };
      attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity, jAddr, jSvc, jChr, jValue, static_cast<jboolean>(withoutResponse));
      if (jValue) attachment.env->DeleteLocalRef(jValue);
      attachment.env->DeleteLocalRef(jAddr);
      attachment.env->DeleteLocalRef(jSvc);
      attachment.env->DeleteLocalRef(jChr);
      attachment.env->DeleteLocalRef(c);
    }
    void setNotifications (const String& seq, const String& deviceId, const String& service, const String& characteristic,
      bool enable, const oro::runtime::core::Service::Callback cb) {
      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
      auto* env = attachment.env;
      jclass cls = env ? bleClass(env) : nullptr;
      auto method = cls ? env->GetStaticMethodID(cls, "setNotifications",
        "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V") : nullptr;
      if (!method) {
        if (env && env->ExceptionCheck()) env->ExceptionClear();
        if (cls) env->DeleteLocalRef(cls);
        return cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"type", "NotSupportedError"}, {"message", "Bluetooth notifications unavailable"}}}}, {});
      }
      const auto key = deviceId + "|" + service + "|" + characteristic;
      pendingNotify[key] = {seq, cb};
      const auto id = env->NewStringUTF(deviceId.c_str());
      const auto svcId = env->NewStringUTF(service.c_str());
      const auto attr = env->NewStringUTF(characteristic.c_str());
      env->CallStaticVoidMethod(cls, method, svc.context.getRuntime()->android.activity, id, svcId, attr, static_cast<jboolean>(enable));
      env->DeleteLocalRef(id);
      env->DeleteLocalRef(svcId);
      env->DeleteLocalRef(attr);
      env->DeleteLocalRef(cls);
    }

    void characteristicStartNotifications(const String& seq, const String& id, const String& service, const String& characteristic, const oro::runtime::core::Service::Callback cb) override {
      setNotifications(seq, id, service, characteristic, true, cb);
    }

    void characteristicStopNotifications(const String& seq, const String& id, const String& service, const String& characteristic, const oro::runtime::core::Service::Callback cb) override {
      setNotifications(seq, id, service, characteristic, false, cb);
    }

    void cancelRequest(const std::string& seq, const oro::runtime::core::Service::Callback cb) override {
      permissionKey.clear();
      permissionResult = nullptr;
      svc.services.timers.clearTimeout(scanTimer);
      auto attachment = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
      if (attachment.env) {
        jclass c = bleClass(attachment.env);
        if (c) {
          jmethodID m = attachment.env->GetStaticMethodID(c, "stopScan", "(Landroid/content/Context;)V");
          if (m) attachment.env->CallStaticVoidMethod(c, m, svc.context.getRuntime()->android.activity);
          attachment.env->DeleteLocalRef(c);
        }
      }
      scanning = false;
	      cb(seq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
	      if (!pendingSeq.empty() && pendingCb) {
	        pendingCb(pendingSeq, JSON::Object::Entries {{"err", JSON::Object::Entries {{"type", "AbortError"}, {"message", "Cancelled"}}}}, oro::runtime::QueuedResponse{});
	        pendingSeq.clear(); pendingCb = nullptr;
	      }
    }

    void setAdvertisementWatch (const String& address, bool enable, const Bluetooth::Callback cb) override {
      auto attach = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
      auto* env = attach.env;
      bool needed = enable || watched.size() > watched.count(address);
      if (needed != !watched.empty()) {
        auto cls = env ? bleClass(env) : nullptr;
        auto method = cls ? env->GetStaticMethodID(cls, "watch", "(Landroid/content/Context;Z)Z") : nullptr;
        bool ok = method && env->CallStaticBooleanMethod(cls, method, svc.context.getRuntime()->android.activity, needed);
        if (env && env->ExceptionCheck()) { env->ExceptionClear(); ok = false; }
        if (cls) env->DeleteLocalRef(cls);
        if (!ok && enable) return cb("", JSON::Object::Entries{{"err", JSON::Object::Entries{{"type","InvalidStateError"},{"message","Bluetooth scan unavailable"}}}}, {});
      }
      if (enable) watched.insert(address);
      else watched.erase(address);
      cb("", JSON::Object::Entries{{"data", JSON::Object{}}}, {});
    }

    void attribute (const String& seq, const Bluetooth::AttributeRequest& req, const Bluetooth::Callback cb) override {
      using Action = Bluetooth::AttributeAction;
      auto attach = JNIEnvironmentAttachment(svc.context.getRuntime()->android.jvm);
      auto* env = attach.env;
      if (env && env->PushLocalFrame(12) == 0) {
        auto cls = bleClass(env);
        auto method = cls ? env->GetStaticMethodID(cls, "attribute",
          "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;J[B)V") : nullptr;
        if (method) {
          const auto token = oro::runtime::crypto::rand64();
          auto value = env->NewByteArray(req.value.size());
          if (value && req.value.size()) env->SetByteArrayRegion(value, 0, req.value.size(), reinterpret_cast<const jbyte*>(req.value.data()));
          const char* op = req.action == Action::IncludedServices ? "includes" : req.action == Action::Descriptors ? "descriptors" :
            req.action == Action::ReadDescriptor ? "read" : "write";
          pendingAttributes[req.address] = {token, seq, cb};
          env->CallStaticVoidMethod(cls, method, svc.context.getRuntime()->android.activity, env->NewStringUTF(req.address.c_str()),
            env->NewStringUTF(req.service.c_str()), env->NewStringUTF(req.characteristic.c_str()), env->NewStringUTF(req.descriptor.c_str()),
            env->NewStringUTF(op), static_cast<jlong>(token), value);
          if (!env->ExceptionCheck()) { env->PopLocalFrame(nullptr); return; }
          pendingAttributes.erase(req.address);
        }
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->PopLocalFrame(nullptr);
      }
      cb(seq, JSON::Object::Entries{{"err", JSON::Object::Entries{{"type","OperationError"},{"message","Android GATT operation unavailable"}}}}, {});
    }
  };
}

namespace {
  void onBackend (std::function<void(AndroidBackend&)> run) {
    std::lock_guard lock(backendMutex);
    auto* backend = g_backend;
    if (!backend) return;
    backend->svc.loop.dispatch([backend, run = std::move(run)] {
      std::lock_guard lock(backendMutex);
      if (g_backend == backend) run(*backend);
    });
  }

  JSON::Object gattStatus (bool ok, const String& message) {
    if (ok) return JSON::Object::Entries{{"data", JSON::Object{}}};
    return JSON::Object::Entries{{"err", JSON::Object::Entries{{"type", "NetworkError"}, {"message", message}}}};
  }
}

extern "C" void oro_bluetooth_android_onDeviceFound(
  const char* id,
  const char* name,
  int rssi,
  const char** services,
  size_t serviceCount,
  const uint16_t* manufacturerIds,
  const unsigned char* const* manufacturerData,
  const size_t* manufacturerLengths,
  size_t manufacturerCount,
  const Map<String, Vector<uint8_t>>& serviceData, int txPower, int appearance
) {
  std::vector<std::string> svc;
  if (services && serviceCount) {
    svc.reserve(serviceCount);
    for (size_t i = 0; i < serviceCount; ++i) {
      svc.emplace_back(services[i] ? services[i] : "");
    }
  }
  std::vector<std::pair<uint16_t, std::vector<uint8_t>>> manufacturer;
  if (manufacturerIds && manufacturerData && manufacturerLengths && manufacturerCount > 0) {
    manufacturer.reserve(manufacturerCount);
    for (size_t i = 0; i < manufacturerCount; ++i) {
      std::vector<uint8_t> bytes;
      const size_t len = manufacturerLengths[i];
      if (len > 0 && manufacturerData[i]) {
        bytes.assign(manufacturerData[i], manufacturerData[i] + len);
      }
      manufacturer.emplace_back(manufacturerIds[i], std::move(bytes));
    }
  }
  onBackend([id = String(id), name = String(name), rssi, svc, manufacturer, serviceData, txPower, appearance](auto& backend) {
    backend.onDeviceFound(id, name, rssi, svc, manufacturer, serviceData, txPower, appearance);
  });
}

extern "C" void oro_bluetooth_android_onPermissions(const char* seq, bool allowed) {
  onBackend([key = String(seq), allowed](auto& backend) {
    if (backend.permissionKey != key || !backend.permissionResult) return;
    backend.permissionKey.clear();
    auto resume = std::move(backend.permissionResult);
    if (allowed) backend.getAvailability("", [&backend](auto, auto result, auto) {
      const auto& data = result.template as<JSON::Object>().get("data").template as<JSON::Object>();
      backend.reportAvailability(backend.svc, data.get("available").template as<JSON::Boolean>().value());
    });
    resume(allowed);
  });
}

extern "C" void oro_bluetooth_android_onNotificationState(const char* id, const char* service, const char* characteristic, bool ok) {
  onBackend([key = String(id) + "|" + service + "|" + characteristic, ok](auto& backend) {
    auto operation = backend.pendingNotify.extract(key);
    if (operation) operation.mapped().second(operation.mapped().first, gattStatus(ok, "Bluetooth notification configuration failed"), {});
  });
}

extern "C" void oro_bluetooth_android_onGattConnected(const char* id, int ok, const char* message) {
  onBackend([id = String(id), ok, message = String(message)](auto& backend) {
    const auto operation = backend.pendingConnect.extract(id);
    if (operation) operation.mapped().second(operation.mapped().first, gattStatus(ok, message), {});
  });
}

extern "C" void oro_bluetooth_android_onGattDisconnected(const char* id, const char*) {
  onBackend([id = String(id)](auto& backend) {
    auto connect = backend.pendingConnect.extract(id);
    if (connect) connect.mapped().second(connect.mapped().first, gattStatus(false, "Bluetooth device disconnected"), {});
    backend.pendingServices.erase(id);
    backend.pendingAttributes.erase(id);
    for (auto* map : {&backend.pendingChars, &backend.pendingRead, &backend.pendingWrite, &backend.pendingNotify}) {
      std::erase_if(*map, [&id](const auto& item) { return item.first.starts_with(id + "|"); });
    }
    backend.svc.disconnected(id);
  });
}

extern "C" void ANDROID_EXTERNAL(bluetooth, BLEManager, onGattServicesChanged) (
  JNIEnv* env, jclass, jstring device
) {
  const auto address = oro::runtime::android::StringWrap(env, device).str();
  onBackend([address](auto& backend) { backend.svc.servicesChanged(address); });
}

extern "C" void ANDROID_EXTERNAL(bluetooth, BLEManager, onAdapterAvailability) (
  JNIEnv*, jclass, jboolean available
) {
  onBackend([available](auto& backend) {
    backend.reportAvailability(backend.svc, available == JNI_TRUE);
  });
}

extern "C" void ANDROID_EXTERNAL(bluetooth, BLEManager, onScanStopped) (JNIEnv*, jclass) {
  onBackend([](auto& backend) {
    for (const auto& address : backend.watched) backend.svc.watchEnded(address);
    backend.watched.clear();
  });
}

extern "C" void ANDROID_EXTERNAL(bluetooth, BLEManager, onAttribute) (
  JNIEnv* env, jclass, jstring device, jlong token, jobjectArray items, jbyteArray value, jint status
) {
  const auto address = oro::runtime::android::StringWrap(env, device).str();
  JSON::Array entries;
  for (jsize i = 0; items && i < env->GetArrayLength(items); ++i) {
    auto item = static_cast<jstring>(env->GetObjectArrayElement(items, i));
    const auto text = oro::runtime::android::StringWrap(env, item).str();
    env->DeleteLocalRef(item);
    if (!text.empty()) entries.push(JSON::Object::Entries{{"id", text.substr(1)}, {"primary", text[0] == 'P'}});
  }
  bytes::Buffer bytes(value ? env->GetArrayLength(value) : 0);
  if (bytes.size()) env->GetByteArrayRegion(value, 0, bytes.size(), reinterpret_cast<jbyte*>(bytes.data()));
  onBackend([=, list = items != nullptr, read = value != nullptr](auto& backend) {
    const auto it = backend.pendingAttributes.find(address);
    if (it == backend.pendingAttributes.end() || it->second.token != static_cast<uint64_t>(token)) return;
    const auto operation = it->second;
    backend.pendingAttributes.erase(it);
    if (status) return operation.cb(operation.seq, JSON::Object::Entries{{"err", JSON::Object::Entries{
      {"type", status == -1 ? "NotFoundError" : "NetworkError"}, {"message", "Android GATT attribute operation failed"}
    }}}, {});
    if (read) {
      http::Headers headers;
      headers.set("content-type", "application/octet-stream");
      headers.set("content-length", static_cast<uint64_t>(bytes.size()));
      return operation.cb(operation.seq, JSON::Object{}, {oro::runtime::crypto::rand64(), 0, bytes.shared(), bytes.size(), headers.str()});
    }
    if (list) return operation.cb(operation.seq, JSON::Object::Entries{{"data", entries}}, {});
    operation.cb(operation.seq, JSON::Object::Entries{{"data", JSON::Object{}}}, {});
  });
}

extern "C" void oro_bluetooth_android_onServicesDiscovered(const char* id, const char** services, size_t n) {
  Vector<String> uuids;
  for (size_t i = 0; i < n; ++i) uuids.emplace_back(services[i]);
  onBackend([id = String(id), uuids](auto& backend) {
    auto operation = backend.pendingServices.extract(id);
    if (!operation) return;
    const auto& entry = operation.mapped();
    JSON::Array found;
    for (const auto& uuid : uuids) {
      if (!entry.hasFilter || entry.filter == Bluetooth::attributeUUID(uuid)) found.push(uuid);
    }
    entry.cb(entry.seq, JSON::Object::Entries{{"data", JSON::Object::Entries{{"services", found}}}}, {});
  });
}

extern "C" void oro_bluetooth_android_onCharacteristicsDiscovered(const char* id, const char* service, const char** chars, size_t n) {
  JSON::Array found;
  for (size_t i = 0; i < n; ++i) found.push(String(chars[i]));
  onBackend([key = String(id) + "|" + service, found](auto& backend) {
    const auto operation = backend.pendingChars.extract(key);
    if (operation) operation.mapped().second(operation.mapped().first,
      JSON::Object::Entries{{"data", JSON::Object::Entries{{"characteristics", found}}}}, {});
  });
}

extern "C" void oro_bluetooth_android_onCharacteristicRead(const char* id, const char* service, const char* characteristic,
  const unsigned char* data, size_t n, bool ok) {
  bytes::Buffer payload(n);
  if (n && data) memcpy(payload.data(), data, n);
  onBackend([key = String(id) + "|" + service + "|" + characteristic, payload, ok](auto& backend) {
    const auto operation = backend.pendingRead.extract(key);
    if (!operation) return;
    const auto& [seq, cb] = operation.mapped();
    if (!ok) return cb(seq, gattStatus(false, "GATT read failed"), {});
    http::Headers headers;
    headers.set("content-type", "application/octet-stream");
    headers.set("content-length", static_cast<uint64_t>(payload.size()));
    cb(seq, JSON::Object{}, oro::runtime::QueuedResponse{oro::runtime::crypto::rand64(), 0,
      payload.shared(), payload.size(), headers.str()});
  });
}

extern "C" void oro_bluetooth_android_onCharacteristicWrite(const char* id, const char* service, const char* characteristic,
  int ok, const char* message) {
  onBackend([key = String(id) + "|" + service + "|" + characteristic, ok, message = String(message)](auto& backend) {
    const auto operation = backend.pendingWrite.extract(key);
    if (operation) operation.mapped().second(operation.mapped().first, gattStatus(ok, message), {});
  });
}

extern "C" void oro_bluetooth_android_onCharacteristicChanged(const char* id, const char* service, const char* characteristic,
  const unsigned char* data, size_t n) {
  bytes::Buffer payload(n);
  if (n) memcpy(payload.data(), data, n);
  onBackend([id = String(id), service = String(service), characteristic = String(characteristic), payload](auto& backend) {
    backend.svc.notifyCharacteristicValue(id, service, characteristic, payload);
  });
}

namespace oro::runtime::core::services {
  std::unique_ptr<Bluetooth::Backend> makeBluetoothBackend(Bluetooth& svc) {
    return std::unique_ptr<Bluetooth::Backend>(new AndroidBackend(svc));
  }
}

#endif // __ANDROID__
