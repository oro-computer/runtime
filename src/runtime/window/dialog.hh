#ifndef ORO_RUNTIME_WINDOW_DIALOG_H
#define ORO_RUNTIME_WINDOW_DIALOG_H

#include "../platform.hh"
#include "../context.hh"
#include "../bytes.hh"

namespace oro::runtime::window {
  // forward
  class Window;
  class Dialog;
}

#if ORO_RUNTIME_PLATFORM_IOS
@interface OROUIPickerDelegate : NSObject<
  UIDocumentPickerDelegate,

  // TODO(@jwerle): use 'PHPickerViewControllerDelegate' instead
  UIImagePickerControllerDelegate,
  UINavigationControllerDelegate
>
  @property (nonatomic) oro::runtime::window::Dialog* dialog;

  // UIDocumentPickerDelegate
  - (void) documentPicker: (UIDocumentPickerViewController*) controller
   didPickDocumentsAtURLs: (NSArray<NSURL*>*) urls;
  - (void) documentPickerWasCancelled: (UIDocumentPickerViewController*) controller;

  // UIImagePickerControllerDelegate
  - (void) imagePickerController: (UIImagePickerController*) picker
   didFinishPickingMediaWithInfo: (NSDictionary<UIImagePickerControllerInfoKey, id>*) info;
  - (void) imagePickerControllerDidCancel: (UIImagePickerController*) picker;
@end
#endif

namespace oro::runtime::window {
  using types::Function;
  using types::String;
  using types::Vector;

  class Dialog {
    public:
      struct FileSystemPickerOptions {
        enum class Type { Open, Save };
        bool prefersDarkMode = false;
        bool directories = false;
        bool multiple = false;
        bool files = false;
        Type type = Type::Open;
        String contentTypes;
        String defaultName;
        String defaultPath;
        String title;
      };

      struct ShareOptions {
        String title;
        String text;
        String url;
        String files;
        bytes::Buffer data;
      };

      using ShowCallback = Function<void(Vector<String>)>;
      using ShareCallback = Function<void(bool, const String&)>;

    #if ORO_RUNTIME_PLATFORM_IOS
      OROUIPickerDelegate* uiPickerDelegate = nullptr;
      Vector<String> delegatedResults;
      std::mutex delegateMutex;
    #endif

    #if ORO_RUNTIME_PLATFORM_MACOS
      void* shareBridge = nullptr;
    #endif

      ShowCallback callback = nullptr;
      ShareCallback shareCallback = nullptr;
    #if ORO_RUNTIME_PLATFORM_ANDROID
      long shareToken = 0;
      long pickerToken = 0;
      long bluetoothToken = 0;
    #endif
      Window* window = nullptr;

      Dialog (Window* window);
      Dialog () = default;
      Dialog (const Dialog&) = delete;
      Dialog (Dialog&&) = delete;
      ~Dialog ();

      Dialog& operator = (const Dialog&) = delete;
      Dialog& operator = (Dialog&&) = delete;

      bool showSaveFilePicker (const FileSystemPickerOptions&, const ShowCallback);
      bool showOpenFilePicker (const FileSystemPickerOptions&, const ShowCallback);
      bool showDirectoryPicker (const FileSystemPickerOptions&, const ShowCallback);
      bool showFileSystemPicker (const FileSystemPickerOptions&, const ShowCallback);
      int chooseDevice (const String& title, const Vector<String>& labels);
      void chooseBluetooth (const String& origin, const Vector<String>& labels, Function<void(int)> callback);
      bool share (const ShareOptions&, const ShareCallback);
  };
}
#endif
