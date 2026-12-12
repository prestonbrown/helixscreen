// SPDX-License-Identifier: GPL-3.0-or-later

// Local network access on Android 17+ (ACCESS_LOCAL_NETWORK): LocalNetworkPermission
// (Java) reports whether the OS refuses the app the LAN, so a failed connection names
// the permission instead of the printer's address (helix::local_network_access_denied).

#ifdef __ANDROID__

#include "platform_info.h"

#include <jni.h>

// NAMESPACE_OK: JNI resolves this by its global C name
extern "C" JNIEXPORT void JNICALL
Java_org_helixscreen_app_LocalNetworkPermission_nativeSetLocalNetworkDenied(JNIEnv* /*env*/,
                                                                            jclass /*cls*/,
                                                                            jboolean denied) {
    helix::set_local_network_access_denied(denied == JNI_TRUE);
}

#endif // __ANDROID__
