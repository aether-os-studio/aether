// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.font;

import java.awt.FontFormatException;
import java.io.File;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;
import sun.font.FontConfigManager.FcCompFont;
import sun.font.FontConfigManager.FontConfigFont;

final class AetherFontFiles {
    private record Face(FontConfigFont font, int style, String genericFamily) {}

    private static List<Path> fontDirectories() {
        var directories = new LinkedHashSet<Path>();
        directories.add(Path.of(SunFontManager.getJDKFontDir()));
        String property = System.getProperty("sun.java2d.fontpath");
        if (property != null && property.startsWith("prepend:"))
            addPaths(directories, property.substring("prepend:".length()));
        if (property == null || property.startsWith("append:") || property.startsWith("prepend:")) {
            directories.add(Path.of("/usr/share/fonts"));
            directories.add(Path.of("/usr/local/share/fonts"));
            directories.add(Path.of(System.getProperty("user.home"), ".local", "share", "fonts"));
            directories.add(Path.of(System.getProperty("user.home"), ".fonts"));
        }
        if (property != null && !property.startsWith("prepend:"))
            addPaths(directories, property.replaceFirst("^append:", ""));
        return List.copyOf(directories);
    }

    private static void addPaths(LinkedHashSet<Path> directories, String path) {
        for (String entry : path.split(Pattern.quote(File.pathSeparator))) {
            if (!entry.isEmpty()) directories.add(Path.of(entry));
        }
    }

    private static List<Path> fontFiles() {
        var files = new LinkedHashSet<Path>();
        for (Path directory : fontDirectories()) {
            if (!Files.isDirectory(directory)) continue;
            try (var tree = Files.walk(directory)) {
                tree.filter(Files::isRegularFile).filter(file -> {
                    String name = file.getFileName().toString().toLowerCase(Locale.ROOT);
                    return name.endsWith(".ttf") || name.endsWith(".otf") || name.endsWith(".ttc");
                }).sorted().forEach(files::add);
            } catch (IOException | UncheckedIOException ex) {
                if (FontUtilities.debugFonts()) FontUtilities.logWarning(ex.toString());
            }
        }
        return List.copyOf(files);
    }

    static String fontPath() {
        var directories = new LinkedHashSet<String>();
        for (Path path : fontFiles()) directories.add(path.getParent().toString());
        return String.join(File.pathSeparator, directories);
    }

    private static String genericFamily(String name) {
        String lower = name.toLowerCase(Locale.ROOT);
        if (lower.contains("mono") || lower.contains("courier")) return "monospace";
        if ((lower.contains("serif") && !lower.contains("sans")) || lower.contains("times"))
            return "serif";
        return "sans";
    }

    static void populate(FcCompFont[] composites, boolean includeFallbacks) {
        var faces = new ArrayList<Face>();
        for (Path path : fontFiles()) {
            int count = 1;
            for (int index = 0; index < count; index++) {
                try {
                    var font = new TrueTypeFont(path.toString(), null, index, true, false);
                    count = font.getFontCount();
                    var entry = new FontConfigFont();
                    entry.familyName = font.getFamilyName(null);
                    entry.fullName = font.getFontName(null);
                    entry.styleStr = Integer.toString(font.getStyle());
                    entry.fontFile = path.toString();
                    faces.add(new Face(entry, font.getStyle(), genericFamily(entry.familyName)));
                } catch (FontFormatException ex) {
                    if (FontUtilities.debugFonts()) FontUtilities.logWarning(ex.toString());
                }
            }
        }
        if (faces.isEmpty()) return;

        for (FcCompFont composite : composites) {
            var ordered = new ArrayList<>(faces);
            ordered.sort(Comparator.comparingInt((Face face) ->
                    (composite.fcFamily.equals(face.genericFamily()) ? 0 : 4)
                    + Integer.bitCount(composite.style ^ face.style())));
            composite.firstFont = ordered.getFirst().font();
            if (includeFallbacks)
                composite.allFonts = ordered.stream().map(Face::font).toArray(FontConfigFont[]::new);
        }
    }
}
