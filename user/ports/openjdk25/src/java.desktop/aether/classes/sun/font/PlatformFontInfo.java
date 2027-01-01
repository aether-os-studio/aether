// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.font;

import sun.awt.FcFontManager;

final class PlatformFontInfo {
    private PlatformFontInfo() {}

    static FontManager createFontManager() {
        return new AetherFontManager();
    }
}

final class AetherFontManager extends FcFontManager {
    // SunFontManager uses these hooks while its constructor is running.
    private FontConfigManager configManager;

    @Override
    public synchronized FontConfigManager getFontConfigManager() {
        if (configManager == null) configManager = new FontConfigManager(AetherFontFiles::populate);
        return configManager;
    }

    @Override
    protected String getFontPath(boolean noType1Fonts) {
        return AetherFontFiles.fontPath();
    }
}
