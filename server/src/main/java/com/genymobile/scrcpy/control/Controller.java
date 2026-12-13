package com.genymobile.scrcpy.control;

import com.genymobile.scrcpy.AndroidVersions;
import com.genymobile.scrcpy.AsyncProcessor;
import com.genymobile.scrcpy.CleanUp;
import com.genymobile.scrcpy.Options;
import com.genymobile.scrcpy.device.Device;
import com.genymobile.scrcpy.display.DisplayInfo;
import com.genymobile.scrcpy.model.DeviceApp;
import com.genymobile.scrcpy.model.Point;
import com.genymobile.scrcpy.model.Position;
import com.genymobile.scrcpy.model.Size;
import com.genymobile.scrcpy.util.Ln;
import com.genymobile.scrcpy.util.LogUtils;
import com.genymobile.scrcpy.video.CameraCapture;
import com.genymobile.scrcpy.audio.PausableAudioCapture;
import com.genymobile.scrcpy.video.CaptureControl;
import com.genymobile.scrcpy.video.NewDisplayCapture;
import com.genymobile.scrcpy.video.SurfaceCapture;
import com.genymobile.scrcpy.video.VideoSource;
import com.genymobile.scrcpy.video.VirtualDisplayListener;
import com.genymobile.scrcpy.wrappers.ClipboardManager;
import com.genymobile.scrcpy.wrappers.InputManager;
import com.genymobile.scrcpy.wrappers.ServiceManager;
import com.genymobile.scrcpy.wrappers.WindowManager;

import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.SystemClock;
import android.util.Pair;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.io.File;
import java.io.IOException;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

public class Controller implements AsyncProcessor, VirtualDisplayListener {

    /*
     * For event injection, there are two display ids:
     *  - the displayId passed to the constructor (which comes from --display-id passed by the client, 0 for the main display);
     *  - the virtualDisplayId used for mirroring, notified by the capture instance via the VirtualDisplayListener interface.
     *
     * (In case the ScreenCapture uses the "SurfaceControl API", then both ids are equals, but this is an implementation detail.)
     *
     * In order to make events work correctly in all cases:
     *  - virtualDisplayId must be used for events relative to the display (mouse and touch events with coordinates);
     *  - displayId must be used for other events (like key events).
     *
     * If a new separate virtual display is created (using --new-display), then displayId == Device.DISPLAY_ID_NONE. In that case, all events are
     * sent to the virtual display id.
     */

    private static final class DisplayData {
        private final int virtualDisplayId;
        private final PositionMapper positionMapper;

        private DisplayData(int virtualDisplayId, PositionMapper positionMapper) {
            this.virtualDisplayId = virtualDisplayId;
            this.positionMapper = positionMapper;
        }
    }

    private static final int DEFAULT_DEVICE_ID = 0;

    // control_msg.h values of the pointerId field in inject_touch_event message
    private static final int POINTER_ID_MOUSE = -1;

    // Interval between simulated user activity events
    private static final long KEEP_ACTIVE_INTERVAL_MS = 4000;

    private static final ScheduledExecutorService EXECUTOR = Executors.newSingleThreadScheduledExecutor();
    private ExecutorService startAppExecutor;

    private Thread thread;
    private Thread keepActiveThread;

    private UhidManager uhidManager;

    private final boolean camera;
    private final int displayId;
    private final boolean supportsInputEvents;
    private final ControlChannel controlChannel;
    private final CleanUp cleanUp;
    private final DeviceMessageSender sender;
    private final boolean clipboardAutosync;
    private final boolean powerOn;
    private final boolean keepActive;

    private final KeyCharacterMap charMap = KeyCharacterMap.load(KeyCharacterMap.VIRTUAL_KEYBOARD);

    private final AtomicBoolean isSettingClipboard = new AtomicBoolean();

    private final AtomicReference<DisplayData> displayData = new AtomicReference<>();
    private final Object displayDataAvailable = new Object(); // condition variable

    private long lastTouchDown;
    private final PointersState pointersState = new PointersState();
    private final MotionEvent.PointerProperties[] pointerProperties = new MotionEvent.PointerProperties[PointersState.MAX_POINTERS];
    private final MotionEvent.PointerCoords[] pointerCoords = new MotionEvent.PointerCoords[PointersState.MAX_POINTERS];

    private boolean keepDisplayPowerOff;

    // --screen-off-while-shown (or SET_SHOW_OPTIONS): the device panel is off while the video is not paused
    private volatile boolean screenOffWhileShown;
    private boolean screenOffByShow;
    // SET_SHOW_OPTIONS: turn the device screen off (lock) when the video is paused (the window is hidden)
    private volatile boolean lockOnHide;

    // Used for resetting video encoding on RESET_VIDEO message or for sending camera controls
    private SurfaceCapture surfaceCapture;

    // Used for pausing the audio on SET_AUDIO_PAUSED message
    private PausableAudioCapture audioCapture;

    public Controller(ControlChannel controlChannel, CleanUp cleanUp, Options options) {
        this.camera = options.getVideoSource() == VideoSource.CAMERA;
        this.controlChannel = controlChannel;
        this.cleanUp = cleanUp;

        if (this.camera) {
            // Unused for camera
            this.displayId = Device.DISPLAY_ID_NONE;
            this.supportsInputEvents = false;
            this.sender = null;
            this.clipboardAutosync = false;
            this.powerOn = false;
            this.keepActive = false;
            this.screenOffWhileShown = false;
            return;
        }

        this.displayId = options.getDisplayId();
        this.screenOffWhileShown = options.getScreenOffWhileShown();

        this.clipboardAutosync = options.getClipboardAutosync();
        this.powerOn = options.getPowerOn();
        this.keepActive = options.getKeepActive();
        initPointers();
        sender = new DeviceMessageSender(controlChannel);

        supportsInputEvents = Device.supportsInputEvents(displayId);
        if (!supportsInputEvents) {
            Ln.w("Input events are not supported for secondary displays before Android 10");
        }

        // Make sure the clipboard manager is always created from the main thread (even if clipboardAutosync is disabled)
        ClipboardManager clipboardManager = ServiceManager.getClipboardManager();
        if (clipboardAutosync) {
            // If control and autosync are enabled, synchronize Android clipboard to the computer automatically
            if (clipboardManager != null) {
                clipboardManager.addPrimaryClipChangedListener(() -> {
                    if (isSettingClipboard.get()) {
                        // This is a notification for the change we are currently applying, ignore it
                        return;
                    }
                    String text = Device.getClipboardText();
                    if (text != null) {
                        DeviceMessage msg = DeviceMessage.createClipboard(text);
                        sender.send(msg);
                    }
                });
            } else {
                Ln.w("No clipboard manager, copy-paste between device and computer will not work");
            }
        }
    }

    @Override
    public void onNewVirtualDisplay(int virtualDisplayId, PositionMapper positionMapper) {
        DisplayData data = new DisplayData(virtualDisplayId, positionMapper);
        DisplayData old = this.displayData.getAndSet(data);
        if (old == null) {
            // The very first time the Controller is notified of a new virtual display
            synchronized (displayDataAvailable) {
                displayDataAvailable.notify();
            }
        }
    }

    public void setAudioCapture(PausableAudioCapture audioCapture) {
        this.audioCapture = audioCapture;
    }

    public void setSurfaceCapture(SurfaceCapture surfaceCapture) {
        this.surfaceCapture = surfaceCapture;
    }

    private UhidManager getUhidManager() {
        if (uhidManager == null) {
            int uhidDisplayId = displayId;
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_35_ANDROID_15) {
                if (displayId == Device.DISPLAY_ID_NONE) {
                    // Mirroring a new virtual display id (using --new-display-id feature) on Android >= 15, where the UHID mouse pointer can be
                    // associated to the virtual display
                    try {
                        // Wait for at most 1 second until a virtual display id is known
                        DisplayData data = waitDisplayData(1000);
                        if (data != null) {
                            uhidDisplayId = data.virtualDisplayId;
                        }
                    } catch (InterruptedException e) {
                        // do nothing
                    }
                }
            }

            String displayUniqueId = null;
            if (uhidDisplayId > 0) {
                // Ignore Device.DISPLAY_ID_NONE and 0 (main display)
                DisplayInfo displayInfo = ServiceManager.getDisplayManager().getDisplayInfo(uhidDisplayId);
                if (displayInfo != null) {
                    displayUniqueId = displayInfo.getUniqueId();
                }
            }
            uhidManager = new UhidManager(sender, displayUniqueId);
        }

        return uhidManager;
    }

    private void initPointers() {
        for (int i = 0; i < PointersState.MAX_POINTERS; ++i) {
            MotionEvent.PointerProperties props = new MotionEvent.PointerProperties();
            props.toolType = MotionEvent.TOOL_TYPE_FINGER;

            MotionEvent.PointerCoords coords = new MotionEvent.PointerCoords();
            coords.orientation = 0;
            coords.size = 0;

            pointerProperties[i] = props;
            pointerCoords[i] = coords;
        }
    }

    private void control() throws IOException {
        // on start, power on the device
        if (!camera && powerOn && displayId == 0 && !Device.isScreenOn(displayId)) {
            Device.pressReleaseKeycode(KeyEvent.KEYCODE_POWER, displayId, Device.INJECT_MODE_ASYNC);

            // dirty hack
            // After POWER is injected, the device is powered on asynchronously.
            // To turn the device screen off while mirroring, the client will send a message that
            // would be handled before the device is actually powered on, so its effect would
            // be "canceled" once the device is turned back on.
            // Adding this delay prevents to handle the message before the device is actually
            // powered on.
            SystemClock.sleep(500);
        }

        boolean alive = true;
        while (!Thread.currentThread().isInterrupted() && alive) {
            alive = handleEvent();
        }
    }

    private void startKeepActiveThread() {
        keepActiveThread = new Thread(() -> {
            try {
                while (true) {
                    Thread.sleep(KEEP_ACTIVE_INTERVAL_MS);
                    int actionDisplayId = getActionDisplayId();
                    if (actionDisplayId != Device.DISPLAY_ID_NONE) {
                        Device.keepActive(actionDisplayId);
                    }
                }
            } catch (InterruptedException e) {
                // ignore
            } catch (Throwable e) {
                Ln.e("Keep active error", e);
            } finally {
                Ln.d("Keep active thread stopped");
            }
        });
        keepActiveThread.setName("keep-active");
        keepActiveThread.setDaemon(true);
        keepActiveThread.start();
    }

    @Override
    public void start(TerminationListener listener) {
        terminationListener = listener;
        if (!camera) {
            startVolumeWatcher();
        }
        if (keepActive) {
            startKeepActiveThread();
        }

        thread = new Thread(() -> {
            try {
                control();
            } catch (IOException e) {
                Ln.e("Controller error", e);
            } finally {
                Ln.d("Controller stopped");
                synchronized (uhidLock) {
                    uhidClosed = true;
                    if (uhidManager != null) {
                        uhidManager.closeAll();
                    }
                }
                listener.onTerminated(true);
            }
        }, "control-recv");
        thread.start();
        if (sender != null) {
            sender.start();
        }
    }

    @Override
    public void stop() {
        if (keepActiveThread != null) {
            keepActiveThread.interrupt();
        }
        if (thread != null) {
            thread.interrupt();
        }
        if (sender != null) {
            sender.stop();
        }
    }

    @Override
    public void join() throws InterruptedException {
        if (thread != null) {
            thread.join();
        }
        if (sender != null) {
            sender.join();
        }
    }

    private boolean handleEvent() throws IOException {
        ControlMessage msg;
        try {
            msg = controlChannel.recv();
        } catch (ControlProtocolException e) {
            Ln.e("Control protocol error", e);
            return false;
        } catch (IOException e) {
            // this is expected on close
            return false;
        }

        lastMessageTime = SystemClock.uptimeMillis();
        int type = msg.getType();
        if (type == ControlMessage.TYPE_HEARTBEAT) {
            startHeartbeatWatchdog();
            return true;
        }

        // Events for all sources (display or camera)
        switch (type) {
            case ControlMessage.TYPE_RESET_VIDEO:
                resetVideo();
                return true;
            case ControlMessage.TYPE_SET_VIDEO_PAUSED:
                setVideoPaused(msg.getOn());
                return true;
            case ControlMessage.TYPE_SET_VOLUME:
                if (!camera) {
                    setMediaVolume(msg.getId());
                }
                return true;
            case ControlMessage.TYPE_SET_ORIENTATION_LOCK:
                if (!camera && displayId == 0) {
                    setOrientationLock(msg.getId());
                }
                return true;
            case ControlMessage.TYPE_SET_SHOW_OPTIONS:
                if (!camera) {
                    setShowOptions(msg.getId());
                }
                return true;
            case ControlMessage.TYPE_WAKE_AND_UNLOCK:
                if (!camera) {
                    wakeAndUnlock(msg.getText());
                }
                return true;
            case ControlMessage.TYPE_SET_AUDIO_PAUSED:
                if (audioCapture != null) {
                    audioCapture.setPaused(msg.getOn());
                }
                return true;
            default:
                // fall through
        }

        if (!camera) {
            switch (type) {
                case ControlMessage.TYPE_INJECT_KEYCODE:
                    if (supportsInputEvents) {
                        injectKeycode(msg.getAction(), msg.getKeycode(), msg.getRepeat(), msg.getMetaState());
                    }
                    return true;
                case ControlMessage.TYPE_INJECT_TEXT:
                    if (supportsInputEvents) {
                        injectText(msg.getText());
                    }
                    return true;
                case ControlMessage.TYPE_INJECT_TOUCH_EVENT:
                    if (supportsInputEvents) {
                        injectTouch(
                                msg.getAction(), msg.getPointerId(), msg.getPosition(), msg.getPressure(), msg.getActionButton(), msg.getButtons());
                    }
                    return true;
                case ControlMessage.TYPE_INJECT_SCROLL_EVENT:
                    if (supportsInputEvents) {
                        injectScroll(msg.getPosition(), msg.getHScroll(), msg.getVScroll(), msg.getButtons());
                    }
                    return true;
                case ControlMessage.TYPE_BACK_OR_SCREEN_ON:
                    if (supportsInputEvents) {
                        pressBackOrTurnScreenOn(msg.getAction());
                    }
                    return true;
                case ControlMessage.TYPE_EXPAND_NOTIFICATION_PANEL:
                    Device.expandNotificationPanel();
                    return true;
                case ControlMessage.TYPE_EXPAND_SETTINGS_PANEL:
                    Device.expandSettingsPanel();
                    return true;
                case ControlMessage.TYPE_COLLAPSE_PANELS:
                    Device.collapsePanels();
                    return true;
                case ControlMessage.TYPE_GET_CLIPBOARD:
                    getClipboard(msg.getCopyKey());
                    return true;
                case ControlMessage.TYPE_SET_CLIPBOARD:
                    setClipboard(msg.getText(), msg.getPaste(), msg.getSequence());
                    return true;
                case ControlMessage.TYPE_SET_IME_SUBTYPE:
                    setImeSubtype(msg.getId());
                    return true;
                case ControlMessage.TYPE_SET_CLIPBOARD_WHEN_UNLOCKED:
                    setClipboardWhenUnlocked(msg.getText());
                    return true;
                case ControlMessage.TYPE_SET_DISPLAY_POWER:
                    if (supportsInputEvents) {
                        setDisplayPower(msg.getOn());
                    }
                    return true;
                case ControlMessage.TYPE_ROTATE_DEVICE:
                    int actionDisplayId = getActionDisplayId();
                    if (actionDisplayId == 0) {
                        // Hold the new orientation (otherwise auto-rotation immediately rotates it back to the physical
                        // orientation) until the video is paused (window hidden) or the session ends
                        // Until the video is paused, then restore the previous state: auto-rotation, or the rotation
                        // that was locked
                        int rotationBefore = Device.getCurrentRotation(0);
                        boolean wasAuto = Device.rotateDeviceAndHold(0);
                        if (!rotationHeld) {
                            rotationHeld = true;
                            rotationHeldWasAuto = wasAuto;
                            rotationBeforeHeld = rotationBefore;
                            if (wasAuto && cleanUp != null) {
                                cleanUp.setRestoreAutoRotation(true);
                            }
                        }
                    } else if (actionDisplayId != Device.DISPLAY_ID_NONE) {
                        Device.rotateDevice(actionDisplayId);
                    }
                    return true;
                case ControlMessage.TYPE_UHID_CREATE:
                    synchronized (uhidLock) {
                        uhidDevices.put(msg.getId(), msg);
                        if (!uhidDetached) {
                            getUhidManager().open(msg.getId(), msg.getVendorId(), msg.getProductId(), msg.getText(), msg.getData());
                        }
                    }
                    return true;
                case ControlMessage.TYPE_UHID_INPUT:
                    synchronized (uhidLock) {
                        if (!uhidDetached) {
                            getUhidManager().writeInput(msg.getId(), msg.getData());
                        }
                    }
                    return true;
                case ControlMessage.TYPE_UHID_DESTROY:
                    synchronized (uhidLock) {
                        uhidDevices.remove(msg.getId());
                        if (!uhidDetached) {
                            getUhidManager().close(msg.getId());
                        }
                    }
                    return true;
                case ControlMessage.TYPE_OPEN_HARD_KEYBOARD_SETTINGS:
                    openHardKeyboardSettings();
                    return true;
                case ControlMessage.TYPE_START_APP:
                    startAppAsync(msg.getText());
                    return true;
                case ControlMessage.TYPE_RESIZE_DISPLAY:
                    resizeDisplay(msg.getWidth(), msg.getHeight());
                    return true;
                case ControlMessage.TYPE_SCAN_FILE:
                    scanFile(msg.getText());
                    return true;
                default:
                    // fall through
            }
        } else {
            assert surfaceCapture instanceof CameraCapture;
            CameraCapture cameraCapture = (CameraCapture) surfaceCapture;
            switch (type) {
                case ControlMessage.TYPE_CAMERA_SET_TORCH:
                    cameraCapture.setTorchEnabled(msg.getOn());
                    return true;
                case ControlMessage.TYPE_CAMERA_ZOOM_IN:
                    cameraCapture.zoomIn();
                    return true;
                case ControlMessage.TYPE_CAMERA_ZOOM_OUT:
                    cameraCapture.zoomOut();
                    return true;
                default:
                    // fall through
            }
        }

        throw new AssertionError("Unexpected message type: " + type);
    }

    private boolean injectKeycode(int action, int keycode, int repeat, int metaState) {
        if (keepDisplayPowerOff && action == KeyEvent.ACTION_UP && (keycode == KeyEvent.KEYCODE_POWER || keycode == KeyEvent.KEYCODE_WAKEUP)) {
            assert displayId != Device.DISPLAY_ID_NONE;
            scheduleDisplayPowerOff(displayId);
        }
        return injectKeyEvent(action, keycode, repeat, metaState, Device.INJECT_MODE_ASYNC);
    }

    private boolean injectChar(char c) {
        String decomposed = KeyComposition.decompose(c);
        char[] chars = decomposed != null ? decomposed.toCharArray() : new char[]{c};
        KeyEvent[] events = charMap.getEvents(chars);
        if (events == null) {
            return false;
        }

        int actionDisplayId = getActionDisplayId();
        if (actionDisplayId != Device.DISPLAY_ID_NONE) {
            for (KeyEvent event : events) {
                if (!Device.injectEvent(event, actionDisplayId, Device.INJECT_MODE_ASYNC)) {
                    return false;
                }
            }
        }
        return true;
    }

    private int injectText(String text) {
        int successCount = 0;
        for (char c : text.toCharArray()) {
            if (!injectChar(c)) {
                Ln.w("Could not inject char u+" + String.format("%04x", (int) c));
                continue;
            }
            successCount++;
        }
        return successCount;
    }

    private Pair<Point, Integer> getEventPointAndDisplayId(Position position) {
        // it hides the field on purpose, to read it with atomic access
        @SuppressWarnings("checkstyle:HiddenField")
        DisplayData displayData = this.displayData.get();
        // In scrcpy, displayData should never be null (a touch event can only be generated from the client when a video frame is present).
        // However, it is possible to send events without video playback when using scrcpy-server alone (except for virtual displays).
        assert displayData != null || displayId != Device.DISPLAY_ID_NONE : "Cannot receive a positional event without a display";

        Point point;
        int targetDisplayId;
        if (displayData != null) {
            point = displayData.positionMapper.map(position);
            if (point == null) {
                if (Ln.isEnabled(Ln.Level.VERBOSE)) {
                    Size eventSize = position.getScreenSize();
                    Size currentSize = displayData.positionMapper.getVideoSize();
                    Ln.v("Ignore positional event generated for size " + eventSize + " (current size is " + currentSize + ")");
                }
                return null;
            }
            targetDisplayId = displayData.virtualDisplayId;
        } else {
            // No display, use the raw coordinates
            point = position.getPoint();
            targetDisplayId = displayId;
        }

        return Pair.create(point, targetDisplayId);
    }

    private boolean injectTouch(int action, long pointerId, Position position, float pressure, int actionButton, int buttons) {
        long now = SystemClock.uptimeMillis();

        Pair<Point, Integer> pair = getEventPointAndDisplayId(position);
        if (pair == null) {
            return false;
        }

        Point point = pair.first;
        int targetDisplayId = pair.second;

        int pointerIndex = pointersState.getPointerIndex(pointerId);
        if (pointerIndex == -1) {
            Ln.w("Too many pointers for touch event");
            return false;
        }
        Pointer pointer = pointersState.get(pointerIndex);
        pointer.setPoint(point);
        pointer.setPressure(pressure);

        int source;
        boolean activeSecondaryButtons = ((actionButton | buttons) & ~MotionEvent.BUTTON_PRIMARY) != 0;
        if (pointerId == POINTER_ID_MOUSE && (action == MotionEvent.ACTION_HOVER_MOVE || activeSecondaryButtons)) {
            // real mouse event, or event incompatible with a finger
            pointerProperties[pointerIndex].toolType = MotionEvent.TOOL_TYPE_MOUSE;
            source = InputDevice.SOURCE_MOUSE;
            pointer.setUp(buttons == 0);
        } else {
            // POINTER_ID_GENERIC_FINGER, POINTER_ID_VIRTUAL_FINGER or real touch from device
            pointerProperties[pointerIndex].toolType = MotionEvent.TOOL_TYPE_FINGER;
            source = InputDevice.SOURCE_TOUCHSCREEN;
            // Buttons must not be set for touch events
            buttons = 0;
            pointer.setUp(action == MotionEvent.ACTION_UP);
        }

        int pointerCount = pointersState.update(pointerProperties, pointerCoords);
        if (pointerCount == 1) {
            if (action == MotionEvent.ACTION_DOWN) {
                lastTouchDown = now;
            }
        } else {
            // secondary pointers must use ACTION_POINTER_* ORed with the pointerIndex
            if (action == MotionEvent.ACTION_UP) {
                action = MotionEvent.ACTION_POINTER_UP | (pointerIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
            } else if (action == MotionEvent.ACTION_DOWN) {
                action = MotionEvent.ACTION_POINTER_DOWN | (pointerIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
            }
        }

        /* If the input device is a mouse (on API >= 23):
         *   - the first button pressed must first generate ACTION_DOWN;
         *   - all button pressed (including the first one) must generate ACTION_BUTTON_PRESS;
         *   - all button released (including the last one) must generate ACTION_BUTTON_RELEASE;
         *   - the last button released must in addition generate ACTION_UP.
         *
         * Otherwise, Chrome does not work properly: <https://github.com/Genymobile/scrcpy/issues/3635>
         */
        if (Build.VERSION.SDK_INT >= AndroidVersions.API_23_ANDROID_6_0 && source == InputDevice.SOURCE_MOUSE) {
            if (action == MotionEvent.ACTION_DOWN) {
                if (actionButton == buttons) {
                    // First button pressed: ACTION_DOWN
                    MotionEvent downEvent = MotionEvent.obtain(lastTouchDown, now, MotionEvent.ACTION_DOWN, pointerCount, pointerProperties,
                            pointerCoords, 0, buttons, 1f, 1f, DEFAULT_DEVICE_ID, 0, source, 0);
                    if (!Device.injectEvent(downEvent, targetDisplayId, Device.INJECT_MODE_ASYNC)) {
                        return false;
                    }
                }

                // Any button pressed: ACTION_BUTTON_PRESS
                MotionEvent pressEvent = MotionEvent.obtain(lastTouchDown, now, MotionEvent.ACTION_BUTTON_PRESS, pointerCount, pointerProperties,
                        pointerCoords, 0, buttons, 1f, 1f, DEFAULT_DEVICE_ID, 0, source, 0);
                if (!InputManager.setActionButton(pressEvent, actionButton)) {
                    return false;
                }
                if (!Device.injectEvent(pressEvent, targetDisplayId, Device.INJECT_MODE_ASYNC)) {
                    return false;
                }

                return true;
            }

            if (action == MotionEvent.ACTION_UP) {
                // Any button released: ACTION_BUTTON_RELEASE
                MotionEvent releaseEvent = MotionEvent.obtain(lastTouchDown, now, MotionEvent.ACTION_BUTTON_RELEASE, pointerCount, pointerProperties,
                        pointerCoords, 0, buttons, 1f, 1f, DEFAULT_DEVICE_ID, 0, source, 0);
                if (!InputManager.setActionButton(releaseEvent, actionButton)) {
                    return false;
                }
                if (!Device.injectEvent(releaseEvent, targetDisplayId, Device.INJECT_MODE_ASYNC)) {
                    return false;
                }

                if (buttons == 0) {
                    // Last button released: ACTION_UP
                    MotionEvent upEvent = MotionEvent.obtain(lastTouchDown, now, MotionEvent.ACTION_UP, pointerCount, pointerProperties,
                            pointerCoords, 0, buttons, 1f, 1f, DEFAULT_DEVICE_ID, 0, source, 0);
                    if (!Device.injectEvent(upEvent, targetDisplayId, Device.INJECT_MODE_ASYNC)) {
                        return false;
                    }
                }

                return true;
            }
        }

        MotionEvent event = MotionEvent.obtain(lastTouchDown, now, action, pointerCount, pointerProperties, pointerCoords, 0, buttons, 1f, 1f,
                DEFAULT_DEVICE_ID, 0, source, 0);
        return Device.injectEvent(event, targetDisplayId, Device.INJECT_MODE_ASYNC);
    }

    private boolean injectScroll(Position position, float hScroll, float vScroll, int buttons) {
        long now = SystemClock.uptimeMillis();

        Pair<Point, Integer> pair = getEventPointAndDisplayId(position);
        if (pair == null) {
            return false;
        }

        Point point = pair.first;
        int targetDisplayId = pair.second;

        MotionEvent.PointerProperties props = pointerProperties[0];
        props.id = 0;

        MotionEvent.PointerCoords coords = pointerCoords[0];
        coords.x = point.getX();
        coords.y = point.getY();
        coords.setAxisValue(MotionEvent.AXIS_HSCROLL, hScroll);
        coords.setAxisValue(MotionEvent.AXIS_VSCROLL, vScroll);

        MotionEvent event = MotionEvent.obtain(lastTouchDown, now, MotionEvent.ACTION_SCROLL, 1, pointerProperties, pointerCoords, 0, buttons, 1f, 1f,
                DEFAULT_DEVICE_ID, 0, InputDevice.SOURCE_MOUSE, 0);
        return Device.injectEvent(event, targetDisplayId, Device.INJECT_MODE_ASYNC);
    }

    /**
     * Schedule a call to set display power to off after a small delay.
     */
    private static void scheduleDisplayPowerOff(int displayId) {
        EXECUTOR.schedule(() -> {
            Ln.i("Forcing display off");
            Device.setDisplayPower(displayId, false);
        }, 200, TimeUnit.MILLISECONDS);
    }

    private boolean pressBackOrTurnScreenOn(int action) {
        boolean injectBack;
        // Device.isScreenOn(displayId) ignores the displayId below Android 14
        if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
            // Inject BACK if the screen is on for the current virtual display id
            int actionDisplayId = getActionDisplayId();
            injectBack = actionDisplayId == Device.DISPLAY_ID_NONE || Device.isScreenOn(actionDisplayId);
        } else {
            // Inject BACK if the display is not the main display, or if the main display is on
            injectBack = displayId != 0 || Device.isScreenOn(0);
        }
        if (injectBack) {
            return injectKeyEvent(action, KeyEvent.KEYCODE_BACK, 0, 0, Device.INJECT_MODE_ASYNC);
        }

        // Screen is off
        // Only press POWER on ACTION_DOWN
        if (action != KeyEvent.ACTION_DOWN) {
            // do nothing
            return true;
        }

        if (keepDisplayPowerOff) {
            assert displayId != Device.DISPLAY_ID_NONE;
            scheduleDisplayPowerOff(displayId);
        }
        return pressReleaseKeycode(KeyEvent.KEYCODE_POWER, Device.INJECT_MODE_ASYNC);
    }

    private void getClipboard(int copyKey) {
        // On Android >= 7, press the COPY or CUT key if requested
        if (copyKey != ControlMessage.COPY_KEY_NONE && Build.VERSION.SDK_INT >= AndroidVersions.API_24_ANDROID_7_0 && supportsInputEvents) {
            int key = copyKey == ControlMessage.COPY_KEY_COPY ? KeyEvent.KEYCODE_COPY : KeyEvent.KEYCODE_CUT;
            // Wait until the event is finished, to ensure that the clipboard text we read just after is the correct one
            pressReleaseKeycode(key, Device.INJECT_MODE_WAIT_FOR_FINISH);
        }

        // If clipboard autosync is enabled, then the device clipboard is synchronized to the computer clipboard whenever it changes, in
        // particular when COPY or CUT are injected, so it should not be synchronized twice. On Android < 7, do not synchronize at all rather than
        // copying an old clipboard content.
        if (!clipboardAutosync) {
            String clipboardText = Device.getClipboardText();
            if (clipboardText != null) {
                DeviceMessage msg = DeviceMessage.createClipboard(clipboardText);
                sender.send(msg);
            }
        }
    }

    private boolean setClipboard(String text, boolean paste, long sequence) {
        isSettingClipboard.set(true);
        boolean ok = Device.setClipboardText(text);
        isSettingClipboard.set(false);
        if (ok) {
            Ln.i("Device clipboard set");
        }

        // On Android >= 7, also press the PASTE key if requested
        if (paste && Build.VERSION.SDK_INT >= AndroidVersions.API_24_ANDROID_7_0 && supportsInputEvents) {
            pressReleaseKeycode(KeyEvent.KEYCODE_PASTE, Device.INJECT_MODE_ASYNC);
        }

        if (sequence != ControlMessage.SEQUENCE_INVALID) {
            // Acknowledgement requested
            DeviceMessage msg = DeviceMessage.createAckClipboard(sequence);
            sender.send(msg);
        }

        return ok;
    }

    // Latest computer clipboard text waiting for the device to be unlocked (TYPE_SET_CLIPBOARD_WHEN_UNLOCKED)
    private String pendingClipboard;
    private boolean pendingClipboardWaiter;

    /**
     * Set the device clipboard now if the device is unlocked, otherwise keep only the latest text and set it as soon
     * as the device is unlocked, however it is unlocked (checked every 500 ms while a text is pending).
     */
    private void setClipboardWhenUnlocked(String text) {
        synchronized (this) {
            pendingClipboard = text;
            if (pendingClipboardWaiter) {
                return; // the waiter will set the latest text
            }
            pendingClipboardWaiter = true;
        }
        Thread waiter = new Thread(() -> {
            try {
                Ln.d("Clipboard: waiting for the device to be unlocked");
                while (com.genymobile.scrcpy.wrappers.WindowManager.isDeviceLocked()) {
                    SystemClock.sleep(500);
                }
            } finally {
                String latest;
                synchronized (this) {
                    latest = pendingClipboard;
                    pendingClipboard = null;
                    pendingClipboardWaiter = false;
                }
                if (latest != null) {
                    Ln.d("Clipboard: device unlocked, setting the pending text");
                    if (!setClipboard(latest, false, ControlMessage.SEQUENCE_INVALID)) {
                        Ln.d("Clipboard: not set (unchanged or failed)");
                    }
                }
            }
        }, "clipboard-when-unlocked");
        waiter.setDaemon(true);
        waiter.start();
    }

    private void openHardKeyboardSettings() {
        Intent intent = new Intent("android.settings.HARD_KEYBOARD_SETTINGS");
        ServiceManager.getActivityManager().startActivity(intent);
    }

    private boolean injectKeyEvent(int action, int keyCode, int repeat, int metaState, int injectMode) {
        int actionDisplayId = getActionDisplayId();
        if (actionDisplayId == Device.DISPLAY_ID_NONE) {
            return false;
        }
        return Device.injectKeyEvent(action, keyCode, repeat, metaState, actionDisplayId, injectMode);
    }

    private boolean pressReleaseKeycode(int keyCode, int injectMode) {
        int actionDisplayId = getActionDisplayId();
        if (actionDisplayId == Device.DISPLAY_ID_NONE) {
            return false;
        }
        return Device.pressReleaseKeycode(keyCode, actionDisplayId, injectMode);
    }

    private int getActionDisplayId() {
        if (displayId != Device.DISPLAY_ID_NONE) {
            // Real screen mirrored, use the source display id
            return displayId;
        }

        // Virtual display created by --new-display, use the virtualDisplayId
        DisplayData data = displayData.get();
        if (data == null) {
            return Device.DISPLAY_ID_NONE;
        }

        return data.virtualDisplayId;
    }

    private void startAppAsync(String name) {
        if (startAppExecutor == null) {
            startAppExecutor = Executors.newSingleThreadExecutor();
        }

        // Listing and selecting the app may take a lot of time
        startAppExecutor.submit(() -> startApp(name));
    }

    private void startApp(String name) {
        boolean forceStopBeforeStart = name.startsWith("+");
        if (forceStopBeforeStart) {
            name = name.substring(1);
        }

        DeviceApp app;
        boolean searchByName = name.startsWith("?");
        if (searchByName) {
            name = name.substring(1);

            Ln.i("Processing Android apps... (this may take some time)");
            List<DeviceApp> apps = Device.findByName(name);
            if (apps.isEmpty()) {
                Ln.w("No app found for name \"" + name + "\"");
                return;
            }

            if (apps.size() > 1) {
                String title = "No unique app found for name \"" + name + "\":";
                Ln.w(LogUtils.buildAppListMessage(title, apps));
                return;
            }

            app = apps.get(0);
        } else {
            app = Device.findByPackageName(name);
            if (app == null) {
                Ln.w("No app found for package \"" + name + "\"");
                return;
            }
        }

        int startAppDisplayId = getStartAppDisplayId();
        if (startAppDisplayId == Device.DISPLAY_ID_NONE) {
            Ln.e("No known display id to start app \"" + name + "\"");
            return;
        }

        Ln.i("Starting app \"" + app.getName() + "\" [" + app.getPackageName() + "] on display " + startAppDisplayId + "...");
        Device.startApp(app.getPackageName(), startAppDisplayId, forceStopBeforeStart);
    }

    private int getStartAppDisplayId() {
        if (displayId != Device.DISPLAY_ID_NONE) {
            return displayId;
        }

        // Mirroring a new virtual display id (using --new-display-id feature)
        try {
            // Wait for at most 1 second until a virtual display id is known
            DisplayData data = waitDisplayData(1000);
            if (data != null) {
                return data.virtualDisplayId;
            }
        } catch (InterruptedException e) {
            // do nothing
        }

        // No display id available
        return Device.DISPLAY_ID_NONE;
    }

    private DisplayData waitDisplayData(long timeoutMillis) throws InterruptedException {
        long deadline = System.currentTimeMillis() + timeoutMillis;

        synchronized (displayDataAvailable) {
            DisplayData data = displayData.get();
            while (data == null) {
                long timeout = deadline - System.currentTimeMillis();
                if (timeout < 0) {
                    return null;
                }
                if (timeout > 0) {
                    displayDataAvailable.wait(timeout);
                }
                data = displayData.get();
            }

            return data;
        }
    }

    private void setDisplayPower(boolean on) {
        // Change the power of the main display when mirroring a virtual display
        int targetDisplayId = displayId != Device.DISPLAY_ID_NONE ? displayId : 0;
        boolean setDisplayPowerOk = Device.setDisplayPower(targetDisplayId, on);
        if (setDisplayPowerOk) {
            // Do not keep display power off for virtual displays: MOD+p must wake up the physical device
            keepDisplayPowerOff = displayId != Device.DISPLAY_ID_NONE && !on;
            Ln.i("Device display turned " + (on ? "on" : "off"));
            if (cleanUp != null) {
                boolean mustRestoreOnExit = !on;
                cleanUp.setRestoreDisplayPower(mustRestoreOnExit);
            }
        }
    }

    /**
     * --screen-off-while-shown: turn the device panel off when shown (the device stays awake and mirrored), back on
     * when hidden. Only for the main display; nothing is changed if the device is asleep.
     */
    private synchronized void setScreenOffWhileShown(boolean shown) {
        if (!screenOffWhileShown || displayId != 0) {
            return;
        }
        if (shown) {
            if (!screenOffByShow && Device.isScreenOn(0)) {
                setDisplayPower(false);
                screenOffByShow = true;
            }
        } else if (screenOffByShow) {
            screenOffByShow = false;
            if (Device.isScreenOn(0)) {
                setDisplayPower(true);
            } else {
                // Asleep: the next wake turns the panel on
                keepDisplayPowerOff = false;
                if (cleanUp != null) {
                    cleanUp.setRestoreDisplayPower(false);
                }
            }
        }
    }

    private synchronized void setShowOptions(int flags) {
        boolean screenOff = (flags & ControlMessage.SHOW_OPTION_SCREEN_OFF) != 0;
        lockOnHide = (flags & ControlMessage.SHOW_OPTION_LOCK_ON_HIDE) != 0;
        Ln.i("Show options: screen off while shown " + screenOff + ", lock on hide " + lockOnHide);
        if (screenOff == screenOffWhileShown) {
            return;
        }
        if (!screenOff) {
            // Turn the panel back on now if it was turned off for the shown window
            setScreenOffWhileShown(false);
        }
        screenOffWhileShown = screenOff;
        if (screenOff && !videoPaused && !unlocking.get()) {
            setScreenOffWhileShown(true);
        }
    }

    /**
     * Lock the device and turn its screen off (without turning the panel back on first), then check that it is
     * really off and locked: lock immediately (the device may otherwise wait a few seconds after the screen turns
     * off), and press SLEEP again if the screen did not turn off.
     */
    private void lockDevice() {
        synchronized (this) {
            if (screenOffByShow) {
                screenOffByShow = false;
                keepDisplayPowerOff = false;
                if (cleanUp != null) {
                    cleanUp.setRestoreDisplayPower(false);
                }
            }
        }
        new Thread(() -> {
            long start = SystemClock.uptimeMillis();
            // An unlock in progress (the window shown and hidden right away) may still be waking the device: wait
            // for it to stop (it stops before typing the PIN when the window is hidden), so that the screen state
            // read below is final
            while (unlocking.get() && SystemClock.uptimeMillis() - start < 3000) {
                SystemClock.sleep(20);
            }
            boolean lockedNow = ServiceManager.getWindowManager().lockNow();
            boolean wentOff = false;
            for (int attempt = 0; attempt < 3 && !wentOff; ++attempt) {
                if (Device.isScreenOn(0)) {
                    Device.pressReleaseKeycode(KeyEvent.KEYCODE_SLEEP, 0, Device.INJECT_MODE_ASYNC);
                }
                long deadline = SystemClock.uptimeMillis() + 1000;
                while (SystemClock.uptimeMillis() < deadline) {
                    if (!Device.isScreenOn(0)) {
                        // Off at least once: never turn it off again (the user may turn it back on)
                        wentOff = true;
                        break;
                    }
                    SystemClock.sleep(50);
                }
            }
            // Without lockNow, the keyguard may lock only after the device "lock after" delay
            long deadline = SystemClock.uptimeMillis() + (lockedNow ? 1000 : 0);
            boolean locked = WindowManager.isDeviceLocked();
            while (!locked && SystemClock.uptimeMillis() < deadline) {
                SystemClock.sleep(50);
                locked = WindowManager.isDeviceLocked();
            }
            long elapsed = SystemClock.uptimeMillis() - start;
            if (wentOff && locked) {
                Ln.i("Lock on hide: screen off and locked in " + elapsed + " ms");
            } else {
                Ln.w("Lock on hide: screen off " + wentOff + ", locked " + locked + " after " + elapsed + " ms");
            }
        }, "lock-on-hide").start();
    }

    // The client sends a heartbeat after 5 s without any other message. A hidden (paused) session never writes
    // anything, so it would never notice a dead connection (the client killed, the network gone) and would stay
    // alive forever, with its UHID keyboard attached: exit after 30 s without any message.
    private static final long HEARTBEAT_TIMEOUT_MS = 30_000;
    private volatile long lastMessageTime;
    private TerminationListener terminationListener;
    private Thread heartbeatWatchdog;

    private void startHeartbeatWatchdog() {
        if (heartbeatWatchdog != null) {
            return;
        }
        heartbeatWatchdog = new Thread(() -> {
            while (true) {
                SystemClock.sleep(5000);
                long idle = SystemClock.uptimeMillis() - lastMessageTime;
                if (idle > HEARTBEAT_TIMEOUT_MS) {
                    Ln.w("No message from the client for " + idle / 1000 + " s, exiting");
                    if (terminationListener != null) {
                        terminationListener.onTerminated(true);
                    }
                    // In case the normal termination blocks
                    SystemClock.sleep(10_000);
                    Ln.w("Forcing exit");
                    System.exit(1);
                }
            }
        }, "heartbeat-watchdog");
        heartbeatWatchdog.setDaemon(true);
        heartbeatWatchdog.start();
    }

    /**
     * Lock the main display orientation (portrait or landscape) until the video is paused, or restore the device
     * setting (ORIENTATION_LOCK_NONE). Apps that request an orientation (a portrait-only launcher) still apply it.
     */
    private void setOrientationLock(int lock) {
        if (lock == ControlMessage.ORIENTATION_LOCK_NONE) {
            restoreHeldRotation();
            return;
        }
        WindowManager wm = ServiceManager.getWindowManager();
        if (!rotationHeld) {
            rotationHeld = true;
            rotationHeldWasAuto = !wm.isRotationFrozen(0);
            rotationBeforeHeld = Device.getCurrentRotation(0);
            if (rotationHeldWasAuto && cleanUp != null) {
                cleanUp.setRestoreAutoRotation(true);
            }
        }
        int rotation = lock == ControlMessage.ORIENTATION_LOCK_PORTRAIT ? 0 : 1;
        Ln.i("Orientation locked: " + (rotation == 0 ? "portrait" : "landscape"));
        wm.freezeRotation(0, rotation);
    }

    private void restoreHeldRotation() {
        if (!rotationHeld) {
            return;
        }
        rotationHeld = false;
        if (rotationHeldWasAuto) {
            Device.restoreAutoRotation(0);
            if (cleanUp != null) {
                cleanUp.setRestoreAutoRotation(false);
            }
        } else {
            Device.restoreLockedRotation(0, rotationBeforeHeld);
        }
    }

    // Media volume, for the client title bar slider: reported when it changes (polled while the video is not paused)
    private volatile int lastReportedVolume = -1;

    private static android.media.AudioManager getAudioManager() {
        return (android.media.AudioManager) com.genymobile.scrcpy.FakeContext.get()
                .getSystemService(android.content.Context.AUDIO_SERVICE);
    }

    private void setMediaVolume(int volume) {
        try {
            getAudioManager().setStreamVolume(android.media.AudioManager.STREAM_MUSIC, volume, 0);
            lastReportedVolume = volume; // the client already shows it
        } catch (RuntimeException e) {
            Ln.w("Could not set the media volume: " + e.getMessage());
        }
    }

    private void startVolumeWatcher() {
        Thread thread = new Thread(() -> {
            int lastMax = -1;
            while (!Thread.currentThread().isInterrupted()) {
                SystemClock.sleep(300);
                if (videoPaused) {
                    lastReportedVolume = -1; // report again when shown
                    continue;
                }
                try {
                    android.media.AudioManager am = getAudioManager();
                    int volume = am.getStreamVolume(android.media.AudioManager.STREAM_MUSIC);
                    int max = am.getStreamMaxVolume(android.media.AudioManager.STREAM_MUSIC);
                    if (volume != lastReportedVolume || max != lastMax) {
                        lastReportedVolume = volume;
                        lastMax = max;
                        sender.send(DeviceMessage.createVolume(volume, max));
                    }
                } catch (RuntimeException e) {
                    Ln.w("Could not get the media volume: " + e.getMessage());
                    return;
                }
            }
        }, "volume-watcher");
        thread.setDaemon(true);
        thread.start();
    }

    private void resetVideo() {
        if (surfaceCapture != null) {
            Ln.i("Video capture reset");
            surfaceCapture.getCaptureControl().reset(CaptureControl.RESET_REASON_CLIENT_RESET);
        }
    }

    // The PIN pad (bouncer) appears a variable time after dismissKeyguard (~0.3 s with the screen on, ~0.5 s or more
    // when waking from doze), and keys typed before it are lost. SystemUI logs when it shows the bouncer: wait for
    // that line, then a short delay for its window to take the input focus. Without the line, wait the fallback.
    private static final String UNLOCK_BOUNCER_LOG_TAG = "PrimaryBouncerInteractor";
    private static final String UNLOCK_BOUNCER_LOG_TEXT = "Show primary bouncer";
    private static final int UNLOCK_AFTER_BOUNCER_MS = 300;
    private static final int UNLOCK_AFTER_BOUNCER_LAYER_MS = 60;
    private static final int UNLOCK_BOUNCER_TIMEOUT_MS = 1500;

    private final AtomicBoolean unlocking = new AtomicBoolean();
    // After a failed attempt, never retry in this session (wrong PINs count toward the lockout)
    private volatile boolean unlockFailed;

    /**
     * Wake the main display and, if the keyguard is locked and a PIN is given, enter the PIN (on a separate thread).
     */
    private void wakeAndUnlock(String pin) {
        if (displayId != 0 || !unlocking.compareAndSet(false, true)) {
            return;
        }
        new Thread(() -> {
            try {
                long start = SystemClock.uptimeMillis();
                if (!Device.isScreenOn(0)) {
                    Device.pressReleaseKeycode(KeyEvent.KEYCODE_WAKEUP, 0, Device.INJECT_MODE_ASYNC);
                    long deadline = SystemClock.uptimeMillis() + 1000;
                    while (!Device.isScreenOn(0) && SystemClock.uptimeMillis() < deadline) {
                        SystemClock.sleep(10);
                    }
                }

                if (pin == null || pin.isEmpty() || unlockFailed || !ServiceManager.getWindowManager().isKeyguardLocked()) {
                    return;
                }

                Process logcat = startBouncerLogcat();
                int delay;
                try {
                    ServiceManager.getWindowManager().dismissKeyguard();
                    delay = waitForBouncerLog(logcat, UNLOCK_BOUNCER_TIMEOUT_MS);
                } finally {
                    if (logcat != null) {
                        logcat.destroy();
                    }
                }
                if (delay >= 0) {
                    SystemClock.sleep(delay);
                    Ln.d("Unlock: bouncer shown after " + (SystemClock.uptimeMillis() - start) + " ms");
                } else {
                    Ln.w("Unlock: bouncer not seen in the log, typing the PIN anyway");
                }
                int failedBefore = getFailedPasswordAttempts();
                for (int i = 0; i < pin.length(); ++i) {
                    if (videoPaused) {
                        // Hidden meanwhile: do not unlock a device nobody is looking at
                        Ln.i("Unlock cancelled: the window was hidden");
                        return;
                    }
                    int digit = pin.charAt(i) - '0';
                    if (digit < 0 || digit > 9) {
                        Ln.w("Unlock: the PIN must contain only digits");
                        return;
                    }
                    Device.pressReleaseKeycode(KeyEvent.KEYCODE_0 + digit, 0, Device.INJECT_MODE_WAIT_FOR_FINISH);
                }
                Device.pressReleaseKeycode(KeyEvent.KEYCODE_ENTER, 0, Device.INJECT_MODE_WAIT_FOR_FINISH);
                long typed = SystemClock.uptimeMillis();

                long deadline = typed + 2000;
                while (ServiceManager.getWindowManager().isKeyguardLocked() && SystemClock.uptimeMillis() < deadline) {
                    SystemClock.sleep(20);
                }
                if (ServiceManager.getWindowManager().isKeyguardLocked()) {
                    int failedAfter = getFailedPasswordAttempts();
                    if (failedBefore < 0 || failedAfter < 0 || failedAfter > failedBefore) {
                        // A wrong PIN counts toward the lockout: never retry in this session
                        unlockFailed = true;
                        Ln.w("Unlock failed (wrong PIN or unknown), no other attempt in this session");
                    } else {
                        // The keys did not reach the PIN pad (no attempt was counted): a later show may retry
                        Ln.w("Unlock failed: the PIN did not reach the PIN pad (no attempt counted)");
                    }
                } else {
                    Ln.i("Unlocked: PIN typed after " + (typed - start) + " ms, unlocked after " + (SystemClock.uptimeMillis() - start) + " ms");
                }
            } finally {
                unlocking.set(false);
                // Attach the keyboard and turn the panel off, deferred by setVideoPaused(false) (unless paused again
                // meanwhile)
                setUhidAttached(!videoPaused);
                if (!videoPaused) {
                    setScreenOffWhileShown(true);
                } else if (lockOnHide && lockedOnHide) {
                    // Hidden during the unlock (which may have completed after the lock): lock again
                    lockDevice();
                }
            }
        }, "unlock").start();
    }

    // Orientation rotated and held by MOD+r (or the title bar), to restore when the video is paused (or on clean up,
    // for auto-rotation): auto-rotation if it was enabled, otherwise the rotation that was locked
    private boolean rotationHeld;
    private boolean rotationHeldWasAuto;
    private int rotationBeforeHeld;

    // UHID devices (the keyboard of --keyboard=uhid) exist only while the video is not paused: a session kept
    // hidden in the background would otherwise look like a permanently attached hardware keyboard, and the
    // device would hide its on-screen keyboard. Recreated with the same parameters on resume.
    // While an unlock is in progress, attaching is deferred to its end: a keyboard plugged in at wake delays the
    // PIN pad (~0.15 s). Accessed from the controller and the unlock threads (uhidLock).
    private final Object uhidLock = new Object();
    private final java.util.Map<Integer, ControlMessage> uhidDevices = new java.util.HashMap<>();
    private boolean uhidDetached;
    private boolean uhidClosed;
    private volatile boolean videoPaused;
    // The client resumed the video (the window was shown) since the last pause: hiding it may lock the device
    private boolean shownByClient;
    // The device was locked on the last hide (an unlock completing after it locks again)
    private volatile boolean lockedOnHide;

    private void setImeSubtype(int hash) {
        // Switch the input method language (for example to match the computer keyboard layout); with a hardware
        // keyboard, Android maps the keys with the layout chosen for that language
        try {
            com.genymobile.scrcpy.util.Settings.putValue(com.genymobile.scrcpy.util.Settings.TABLE_SECURE,
                    "selected_input_method_subtype", String.valueOf(hash));
            Ln.i("Input method subtype set: " + hash);
        } catch (Exception e) {
            Ln.w("Could not set the input method subtype: " + e.getMessage());
        }
    }

    private void setUhidAttached(boolean attached) {
        synchronized (uhidLock) {
            setUhidAttachedLocked(attached);
        }
    }

    private void setUhidAttachedLocked(boolean attached) {
        if (attached != uhidDetached || uhidClosed) {
            return;
        }
        if (uhidDevices.isEmpty()) {
            uhidDetached = !attached;
            return;
        }
        for (ControlMessage m : uhidDevices.values()) {
            if (attached) {
                try {
                    getUhidManager().open(m.getId(), m.getVendorId(), m.getProductId(), m.getText(), m.getData());
                } catch (IOException e) {
                    Ln.w("Could not recreate UHID device " + m.getId() + ": " + e.getMessage());
                }
            } else {
                getUhidManager().close(m.getId());
            }
        }
        uhidDetached = !attached;
        Ln.i(attached ? "UHID devices attached" : "UHID devices detached");
    }

    /**
     * The number of failed unlock attempts ("dumpsys device_policy"), or -1 if unknown.
     */
    private static int getFailedPasswordAttempts() {
        try {
            Process p = new ProcessBuilder("dumpsys", "device_policy").redirectErrorStream(true).start();
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream()))) {
                String line;
                while ((line = r.readLine()) != null) {
                    int i = line.indexOf("mFailedPasswordAttempts=");
                    if (i != -1) {
                        p.destroy();
                        return Integer.parseInt(line.substring(i + "mFailedPasswordAttempts=".length()).trim());
                    }
                }
            }
        } catch (IOException | NumberFormatException e) {
            Ln.w("Could not read the failed unlock attempts: " + e.getMessage());
        }
        return -1;
    }

    private static Process startBouncerLogcat() {
        // Only the lines logged from now on (-T with the current time)
        String now = new java.text.SimpleDateFormat("MM-dd HH:mm:ss.SSS", java.util.Locale.US).format(new java.util.Date());
        try {
            return new ProcessBuilder("logcat", "-v", "brief", "-T", now, "-s", UNLOCK_BOUNCER_LOG_TAG + ":I", "SurfaceFlinger:I").redirectErrorStream(true).start();
        } catch (IOException e) {
            Ln.w("Unlock: could not start logcat: " + e.getMessage());
            return null;
        }
    }

    /**
     * Wait for SystemUI to show the PIN pad: its "Show primary bouncer" line, then (on Samsung) SurfaceFlinger making
     * the "Bouncer" layer visible, which can come ~150 ms later (keys typed before it are lost).
     *
     * @return the delay to wait before typing, or -1 if the bouncer was not seen at all
     */
    private static int waitForBouncerLog(Process logcat, int timeoutMs) {
        long deadline = SystemClock.uptimeMillis() + timeoutMs;
        if (logcat == null) {
            SystemClock.sleep(timeoutMs);
            return -1;
        }
        java.io.InputStream in = logcat.getInputStream();
        StringBuilder line = new StringBuilder();
        boolean requested = false;
        boolean layerShown = false;
        try {
            while (SystemClock.uptimeMillis() < deadline) {
                if (in.available() == 0) {
                    SystemClock.sleep(5);
                    continue;
                }
                int c = in.read();
                if (c == -1) {
                    break;
                }
                if (c != '\n') {
                    line.append((char) c);
                    continue;
                }
                if (line.indexOf(UNLOCK_BOUNCER_LOG_TEXT) != -1 && !requested) {
                    requested = true;
                    // Wait at most 600 ms more for the layer
                    deadline = Math.min(deadline, SystemClock.uptimeMillis() + 600);
                } else if (line.indexOf("Bouncer#") != -1 && line.indexOf("to(0)") != -1) {
                    layerShown = true;
                }
                line.setLength(0);
                if (requested && layerShown) {
                    return UNLOCK_AFTER_BOUNCER_LAYER_MS;
                }
            }
        } catch (IOException e) {
            Ln.w("Unlock: could not read logcat: " + e.getMessage());
        }
        if (requested) {
            return UNLOCK_AFTER_BOUNCER_MS; // no layer line (not Samsung?): a safer fixed delay
        }
        long remaining = deadline - SystemClock.uptimeMillis();
        if (remaining > 0) {
            SystemClock.sleep(remaining);
        }
        return -1;
    }

    private void setVideoPaused(boolean paused) {
        // Lock on hide only on a shown -> hidden transition requested by the client: not when a session starts hidden
        // (--start-hidden, a background reconnect while the device is in use) nor on repeated pause requests
        boolean wasShown = shownByClient;
        shownByClient = !paused;
        if (!paused) {
            lockedOnHide = false;
        }
        videoPaused = paused;
        if (paused) {
            setUhidAttached(false);
            if (lockOnHide && displayId == 0 && wasShown) {
                lockedOnHide = true;
                lockDevice();
            } else {
                setScreenOffWhileShown(false);
            }
        } else if (!unlocking.get()) {
            setUhidAttached(true);
            setScreenOffWhileShown(true);
        } else {
            Ln.d("UHID devices attached and screen turned off after the unlock");
        }
        if (paused) {
            restoreHeldRotation();
        }
        if (surfaceCapture != null) {
            surfaceCapture.getCaptureControl().setPaused(paused);
        }
    }

    private void resizeDisplay(int width, int height) {
        NewDisplayCapture newDisplayCapture = (NewDisplayCapture) surfaceCapture;
        newDisplayCapture.requestResize(width, height);
    }

    private void scanFile(String path) {
        try {
            @SuppressWarnings("deprecation")
            Intent intent = new Intent(Intent.ACTION_MEDIA_SCANNER_SCAN_FILE, Uri.fromFile(new File(path)));
            Device.sendBroadcast(intent);
        } catch (Throwable t) {
            Ln.e("MediaStore scan failed for " + path, t);
        }
    }
}
