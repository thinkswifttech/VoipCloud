import Cocoa
import FlutterMacOS

class MainFlutterWindow: NSWindow {
  private var linphoneBridge: LinphoneFlutterBridge?
  private var filesChannel: FlutterMethodChannel?

  /// The red close button only hides the window. The app keeps running for
  /// calls, and the same window object must stay alive so the Dock icon can
  /// bring it back (Quit VoipCloud still quits).
  override func close() {
    orderOut(nil)
  }

  /// Releases the phone line before the app exits.
  func shutdownPhone() {
    linphoneBridge?.shutdown()
  }

  override func awakeFromNib() {
    let flutterViewController = FlutterViewController()
    var windowFrame = self.frame
    windowFrame.size.width = max(windowFrame.size.width, 480)
    windowFrame.size.height = max(windowFrame.size.height, 640)
    self.contentViewController = flutterViewController
    self.minSize = NSSize(width: 480, height: 640)
    // Closing the window must only hide it: if it is released, clicking the Dock
    // icon has no window to bring back (the app keeps running for calls).
    self.isReleasedWhenClosed = false
    self.collectionBehavior.insert(.fullScreenNone)
    self.standardWindowButton(.zoomButton)?.isEnabled = false
    let frameName = NSWindow.FrameAutosaveName("VoipCloudMainWindow")
    if !self.setFrameUsingName(frameName) {
      self.setFrame(windowFrame, display: true)
    }
    self.setFrameAutosaveName(frameName)

    RegisterGeneratedPlugins(registry: flutterViewController)
    linphoneBridge = LinphoneFlutterBridge(
      binaryMessenger: flutterViewController.engine.binaryMessenger
    )

    // The update helper waits for this app to quit, so quit properly (the SIP
    // registration is released) rather than killing the process.
    let update = FlutterMethodChannel(
      name: "voipcloud/mac_update",
      binaryMessenger: flutterViewController.engine.binaryMessenger
    )
    update.setMethodCallHandler { call, result in
      guard call.method == "quit" else {
        result(FlutterMethodNotImplemented)
        return
      }
      result(nil)
      DispatchQueue.main.async { NSApp.terminate(nil) }
    }

    // Copy an image so it can be pasted into another app.
    let files = FlutterMethodChannel(
      name: "voipcloud/files",
      binaryMessenger: flutterViewController.engine.binaryMessenger
    )
    files.setMethodCallHandler { call, result in
      guard call.method == "copyImage" else {
        result(FlutterMethodNotImplemented)
        return
      }
      let arguments = call.arguments as? [String: Any] ?? [:]
      guard let bytes = arguments["bytes"] as? FlutterStandardTypedData,
            !bytes.data.isEmpty,
            let image = NSImage(data: bytes.data)
      else {
        result(FlutterError(
          code: "INVALID_ARGS",
          message: "An image is required.",
          details: nil
        ))
        return
      }
      let pasteboard = NSPasteboard.general
      pasteboard.clearContents()
      result(pasteboard.writeObjects([image]))
    }
    filesChannel = files

    super.awakeFromNib()
  }
}
