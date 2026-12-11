// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

import javax.xml.parsers.DocumentBuilderFactory;

import org.w3c.dom.Document;
import org.w3c.dom.Element;
import org.w3c.dom.NodeList;

/**
 * Host test for the launcher's shortcuts (no Android, no device): every shortcut's
 * target activity must be declared in the manifest and exported, or the launcher
 * (another app) cannot start it — the launch fails and the launcher falls back to
 * the main activity, which looks like the app restarting. That is what opening
 * Settings did on pf3.8.6: SettingsActivity was exported="false" while being the
 * target of the launcher's shortcut (app/res/xml/shortcuts.xml).
 *
 * The manifest and the shortcuts are the sources (app/AndroidManifest.xml and
 * app/res/xml/shortcuts.xml), found by walking up from the working directory.
 */
public final class ShortcutTest {
    public static void main(String[] args) throws Exception {
        int failures = 0;
        File root = repoRoot();
        failures += check("repo root found", root != null, true);
        if (root == null) {
            System.out.println("ShortcutTest: no app/AndroidManifest.xml above " + new File(".").getAbsolutePath());
            System.exit(1);
        }

        Document manifest = parse(new File(root, "app/AndroidManifest.xml"));
        String pkg = manifest.getDocumentElement().getAttribute("package");
        Map<String, Boolean> exported = new HashMap<String, Boolean>();
        NodeList activities = manifest.getElementsByTagName("activity");
        for (int i = 0; i < activities.getLength(); i++) {
            Element a = (Element) activities.item(i);
            String name = resolve(pkg, a.getAttribute("android:name"));
            if (name.length() > 0) exported.put(name, Boolean.valueOf("true".equals(a.getAttribute("android:exported"))));
        }
        failures += check("MainActivity is exported", exported.get("dev.idroid.panel.MainActivity"), Boolean.TRUE);

        Document shortcuts = parse(new File(root, "app/res/xml/shortcuts.xml"));
        List<String> targets = new ArrayList<String>();
        NodeList intents = shortcuts.getElementsByTagName("intent");
        for (int i = 0; i < intents.getLength(); i++) {
            String target = resolve(pkg, ((Element) intents.item(i)).getAttribute("android:targetClass"));
            if (target.length() > 0) targets.add(target);
        }
        failures += check("at least one shortcut target", targets.size() > 0, true);
        for (int i = 0; i < targets.size(); i++) {
            String target = targets.get(i);
            failures += check(target + " is declared", Boolean.valueOf(exported.containsKey(target)), Boolean.TRUE);
            failures += check(target + " is exported", exported.get(target), Boolean.TRUE);
        }

        if (failures > 0) {
            System.out.println("ShortcutTest: " + failures + " failures");
            System.exit(1);
        }
        System.out.println("ShortcutTest: ok");
    }

    /** The repo root: the directory above the working directory that has app/AndroidManifest.xml. */
    private static File repoRoot() {
        File dir = new File(System.getProperty("user.dir")).getAbsoluteFile();
        while (dir != null) {
            if (new File(dir, "app/AndroidManifest.xml").isFile()) return dir;
            dir = dir.getParentFile();
        }
        return null;
    }

    private static Document parse(File f) throws Exception {
        DocumentBuilderFactory factory = DocumentBuilderFactory.newInstance();
        factory.setNamespaceAware(false);
        Document d = factory.newDocumentBuilder().parse(f);
        d.getDocumentElement().normalize();
        return d;
    }

    /** An activity class name as the manifest writes it, made fully qualified. */
    private static String resolve(String pkg, String name) {
        if (name == null || name.length() == 0) return "";
        if (name.indexOf('.') < 0) return pkg + "." + name;
        if (name.charAt(0) == '.') return pkg + name;
        return name;
    }

    private static int check(String name, Boolean got, Boolean want) {
        if (got == null || !got.equals(want)) {
            System.out.println("ShortcutTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }

    private static int check(String name, boolean got, boolean want) {
        if (got != want) {
            System.out.println("ShortcutTest: " + name + ": " + got + ", want " + want);
            return 1;
        }
        return 0;
    }
}
