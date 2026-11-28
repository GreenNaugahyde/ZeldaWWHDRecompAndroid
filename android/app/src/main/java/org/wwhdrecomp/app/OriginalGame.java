package org.wwhdrecomp.app;

import android.content.SharedPreferences;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.Map;

/**
 * Mods > Original game (issue #82): every setting that changes the game from the Wii U version, back to the game's own
 * in one go: the Mods tab (jump, moon jump, climbing, speeds, cheats, Link's colours, loot, mod packs and player
 * models) and the Game tab's gameplay switches (doors, scenes, fast forward, instant text, hit freezes, picto pages,
 * the postbox, Link's clothes). The settings as they were are kept ("original_game_saved", JSON of key -> value, null
 * for a key that wasn't set) so one tap puts them back. Controls (also slow walk and the mods' own buttons), the camera,
 * graphics and sounds stay as they are.
 * A sub-setting (double jump, the moon jump's speeds, an L3 mode) stays too: without its mod it does nothing.
 */
final class OriginalGame {
    private static final String SAVED = "original_game_saved";

    private OriginalGame() {}

    // key and the game's own value: Boolean / Integer, or null for "not set" (the setting's default is the game's)
    private static void add(Map<String, Object> m, String key, Object original) { m.put(key, original); }

    private static Map<String, Object> keys(MainActivity a) {
        Map<String, Object> m = new java.util.LinkedHashMap<>();
        // MainActivity.MODS without the camera's (0 direct camera, 1 first person: Controls > Camera)
        for (int i = 2; i < MainActivity.MODS.length; i++) add(m, MainActivity.MODS[i], null);
        add(m, "mod_jump", null);
        for (String c : MainActivity.CHEATS_INFINITE) add(m, c, null);  // (the moon jump among them)
        for (String mod : new String[] {"mod_run", "mod_swim", "mod_climb", "mod_sidle"}) add(m, mod + "_speed", null);
        add(m, "mod_seamless_houses", null);
        add(m, "hit_stop_off", null);
        add(m, "mod_no_hit_stop", null);
        add(m, "postbox_mail", false);  // (on by default, not in the Wii U game)
        add(m, "picto_subject", false);
        add(m, "link_clothes", null);
        for (int f = 1; f <= LinkColors.FILES; f++) add(m, LinkColors.prefOn(f), null);
        for (int f = 1; f <= PlayerModels.FILES; f++) add(m, PlayerModels.pref(f), null);
        for (Loot L : new Loot[] {Loot.SWORDS, Loot.SHIELDS, Loot.HELMETS, Loot.CHESTS, Loot.OUTFITS})
            for (int f = 1; f <= Loot.FILES; f++) add(m, L.pref(f), null);
        // mod packs: each one switched on, in every list (one for all, or each save file's)
        for (String k : a.prefs.getAll().keySet())
            if (k.matches("pack_(f\\d+_)?on_.+")) add(m, k, null);
        return m;
    }

    private static Object now(SharedPreferences p, String key) { return p.getAll().get(key); }

    // a setting that differs from the game's: set to something other than its default-off value
    private static boolean differs(Object now, Object original) {
        if (original != null) return now != null ? !now.equals(original) : true;  // (unset: its default, on)
        if (now == null) return false;
        if (now instanceof Boolean) return (Boolean) now;
        if (now instanceof Integer) {
            int v = (Integer) now;
            return v != 0 && v != 100;  // (speeds: 100 is the game's; hit freezes / clothes: 0)
        }
        return true;  // (a string: a chosen loot item or player model)
    }

    /** how many settings now differ from the game's own */
    static int countOn(MainActivity a) {
        int n = 0;
        for (Map.Entry<String, Object> e : keys(a).entrySet())
            if (differs(now(a.prefs, e.getKey()), e.getValue())) n++;
        return n;
    }

    /** settings were turned off here and can be put back */
    static boolean canRestore(MainActivity a) { return a.prefs.contains(SAVED); }

    /** everything to the game's own; the settings as they were kept for restore() */
    static void turnOff(MainActivity a) {
        // (turned off before and some turned on again since: those join the ones kept then)
        JSONObject saved;
        try {
            saved = new JSONObject(a.prefs.getString(SAVED, "{}"));
        } catch (JSONException ex) {
            saved = new JSONObject();
        }
        int kept = saved.length();
        SharedPreferences.Editor e = a.prefs.edit();
        boolean seamless = a.prefs.getBoolean("mod_seamless_houses", false);
        try {
            for (Map.Entry<String, Object> k : keys(a).entrySet()) {
                Object was = now(a.prefs, k.getKey());
                if (!differs(was, k.getValue())) continue;
                saved.put(k.getKey(), was == null ? JSONObject.NULL : was);
                put(e, k.getKey(), k.getValue());
            }
        } catch (JSONException ignored) {
        }
        if (saved.length() == kept) return;
        e.putString(SAVED, saved.toString()).commit();
        changed(a, seamless);
    }

    /** the settings as they were before turnOff() */
    static void restore(MainActivity a) {
        String s = a.prefs.getString(SAVED, null);
        if (s == null) return;
        boolean seamless = a.prefs.getBoolean("mod_seamless_houses", false);
        SharedPreferences.Editor e = a.prefs.edit();
        try {
            JSONObject saved = new JSONObject(s);
            for (java.util.Iterator<String> it = saved.keys(); it.hasNext(); ) {
                String k = it.next();
                Object v = saved.get(k);
                put(e, k, v == JSONObject.NULL ? null : v);
            }
        } catch (JSONException ignored) {
        }
        e.remove(SAVED).commit();
        changed(a, seamless);
    }

    private static void put(SharedPreferences.Editor e, String key, Object v) {
        if (v == null) e.remove(key);
        else if (v instanceof Boolean) e.putBoolean(key, (Boolean) v);
        else if (v instanceof Integer) e.putInt(key, (Integer) v);
        else if (v instanceof Long) e.putLong(key, (Long) v);
        else if (v instanceof Float) e.putFloat(key, (Float) v);
        else if (v instanceof Double) e.putFloat(key, ((Double) v).floatValue());  // (JSON keeps floats as doubles)
        else e.putString(key, v.toString());
    }

    // the changed settings to the running game (as each row of the menu would); the mod packs at the next start
    private static void changed(MainActivity a, boolean seamlessBefore) {
        a.applyGameOptions();
        boolean seamless = a.prefs.getBoolean("mod_seamless_houses", false);
        if (seamless != seamlessBefore) Native.setOption("mod_seamless_houses", seamless ? 1 : 0);
        if (a.controlsView() != null) {
            a.controlsView().setClimbHud(a.prefs.getBoolean("mod_climb", false));
            a.controlsView().invalidate();  // (the jump / moon jump buttons)
        }
        Loot.handOver(a);
        PlayerModels.handOver(a);
        LinkColors.remakeSoon(a);
        java.io.File f = new java.io.File(ModPacks.dir(a.baseDir()), "enabled.txt");
        String before = read(f);
        if (startPacks == null && !a.packsChanged) startPacks = before;  // (the list the game runs with)
        ModPacks.writeEnabled(a.baseDir(), a.prefs);
        String after = read(f);
        if (after.equals(startPacks)) a.packsChanged = false;  // (off and back on: the running list again, no restart)
        else if (!before.equals(after)) a.markPacksChanged();  // (leaving the menu offers the restart)
    }

    private static String startPacks;

    private static String read(java.io.File f) {
        try {
            return new String(java.nio.file.Files.readAllBytes(f.toPath()), java.nio.charset.StandardCharsets.UTF_8);
        } catch (java.io.IOException | RuntimeException e) {
            return "";
        }
    }
}
