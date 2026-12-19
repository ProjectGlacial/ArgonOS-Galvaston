package org.lineageos.pcpreferredapps;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.content.res.Resources;
import android.os.UserManager;
import android.provider.Settings;
import android.text.TextUtils;

import org.xmlpull.v1.XmlPullParserException;

import java.io.IOException;
import java.util.HashSet;
import java.util.Set;

/**
 * Whether anyone on this PC has a screen reader on: an enabled accessibility service with spoken feedback (TalkBack,
 * BackTalk and the like; not the key mapper's or other silent services) in user 0 (the login screen's own, from
 * Ctrl+Alt+Z or its "Screen reader" button) or in any person's user. Read at the login screen, when nobody has
 * signed in yet, so it goes by each user's stored setting and the services installed for that user.
 */
final class ScreenReaderUsers {
    // The people's users are stopped and locked at the login screen: their services count either way.
    private static final int QUERY_FLAGS = PackageManager.GET_META_DATA
            | PackageManager.MATCH_DIRECT_BOOT_AWARE | PackageManager.MATCH_DIRECT_BOOT_UNAWARE;

    private ScreenReaderUsers() {}

    static boolean isAnyOn(Context context) {
        final UserManager users = context.getSystemService(UserManager.class);
        return users.getAliveUsers().stream().anyMatch(user -> isOnFor(context, user.id));
    }

    private static boolean isOnFor(Context context, int userId) {
        final Set<ComponentName> enabled = readEnabled(context, userId);
        if (enabled.isEmpty()) {
            return false;
        }
        final Intent intent = new Intent(AccessibilityService.SERVICE_INTERFACE);
        return context.getPackageManager().queryIntentServicesAsUser(intent, QUERY_FLAGS, userId).stream()
                .filter(info -> enabled.contains(new ComponentName(info.serviceInfo.packageName, info.serviceInfo.name)))
                .anyMatch(info -> isSpoken(context, info));
    }

    private static Set<ComponentName> readEnabled(Context context, int userId) {
        final String flat = Settings.Secure.getStringForUser(context.getContentResolver(),
                Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES, userId);
        final Set<ComponentName> enabled = new HashSet<>();
        if (TextUtils.isEmpty(flat)) {
            return enabled;
        }
        final TextUtils.SimpleStringSplitter splitter = new TextUtils.SimpleStringSplitter(':');
        splitter.setString(flat);
        for (String name : splitter) {
            final ComponentName component = ComponentName.unflattenFromString(name);
            if (component != null) {
                enabled.add(component);
            }
        }
        return enabled;
    }

    private static boolean isSpoken(Context context, ResolveInfo info) {
        try {
            return (new AccessibilityServiceInfo(info, context).feedbackType
                    & AccessibilityServiceInfo.FEEDBACK_SPOKEN) != 0;
        } catch (XmlPullParserException | IOException | Resources.NotFoundException e) {
            return false;
        }
    }
}
