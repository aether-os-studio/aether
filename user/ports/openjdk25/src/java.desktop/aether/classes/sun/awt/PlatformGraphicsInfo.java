// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.awt;

import java.awt.AWTException;
import java.awt.Frame;
import java.awt.GraphicsDevice;
import java.awt.GraphicsEnvironment;
import java.awt.HeadlessException;
import java.awt.PrintJob;
import java.awt.SystemTray;
import java.awt.Toolkit;
import java.awt.TrayIcon;
import java.awt.Window;
import java.awt.datatransfer.Clipboard;
import java.awt.font.TextAttribute;
import java.awt.im.InputMethodHighlight;
import java.awt.im.spi.InputMethodDescriptor;
import java.awt.peer.FramePeer;
import java.awt.peer.KeyboardFocusManagerPeer;
import java.awt.peer.SystemTrayPeer;
import java.awt.peer.TrayIconPeer;
import java.util.Map;
import java.util.Properties;
import sun.java2d.SunGraphicsEnvironment;

public final class PlatformGraphicsInfo {
    private PlatformGraphicsInfo() {}

    public static GraphicsEnvironment createGE() {
        return new AetherGraphicsEnvironment();
    }

    public static Toolkit createToolkit() {
        return new AetherToolkit();
    }

    public static boolean getDefaultHeadlessProperty() {
        return true;
    }

    public static String getDefaultHeadlessMessage() {
        return "AWT screen devices are unavailable on Aether.";
    }
}

final class AetherGraphicsEnvironment extends SunGraphicsEnvironment {
    @Override
    protected int getNumScreens() {
        return 0;
    }

    @Override
    protected GraphicsDevice makeScreenDevice(int screen) {
        throw new HeadlessException();
    }

    @Override
    public boolean isDisplayLocal() {
        return true;
    }
}

final class AetherToolkit extends SunToolkit {
    @Override
    public FramePeer createLightweightFrame(LightweightFrame target) {
        throw new HeadlessException();
    }

    @Override
    public TrayIconPeer createTrayIcon(TrayIcon target) {
        throw new HeadlessException();
    }

    @Override
    public SystemTrayPeer createSystemTray(SystemTray target) {
        throw new HeadlessException();
    }

    @Override
    public KeyboardFocusManagerPeer getKeyboardFocusManagerPeer() {
        throw new HeadlessException();
    }

    @Override
    public int getScreenResolution() {
        throw new HeadlessException();
    }

    @Override
    public PrintJob getPrintJob(Frame frame, String title, Properties properties) {
        throw new HeadlessException();
    }

    @Override
    public Clipboard getSystemClipboard() {
        throw new HeadlessException();
    }

    @Override
    public Map<TextAttribute, ?> mapInputMethodHighlight(InputMethodHighlight highlight) {
        return Map.of();
    }

    @Override
    public InputMethodDescriptor getInputMethodAdapterDescriptor() throws AWTException {
        return null;
    }

    @Override
    public void grab(Window window) {
        throw new HeadlessException();
    }

    @Override
    public void ungrab(Window window) {
        throw new HeadlessException();
    }

    @Override
    protected boolean syncNativeQueue(long timeout) {
        return false;
    }

    @Override
    public boolean isTraySupported() {
        return false;
    }

    @Override
    public boolean isDesktopSupported() {
        return false;
    }

    @Override
    public boolean isTaskbarSupported() {
        return false;
    }

    @Override
    public void sync() {}

    @Override
    public void beep() {}
}
