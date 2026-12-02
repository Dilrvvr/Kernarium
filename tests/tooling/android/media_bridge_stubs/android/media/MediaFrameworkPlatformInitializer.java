// SPDX-License-Identifier: GPL-2.0-or-later
package android.media;

/** Stand-in shaped after the platform's initializer: the session manager takes its service from here. */
public class MediaFrameworkPlatformInitializer {
    public static int initialised;

    private MediaFrameworkPlatformInitializer() {}

    public static void setMediaServiceManager(MediaServiceManager manager) {
        initialised++;
    }
}
