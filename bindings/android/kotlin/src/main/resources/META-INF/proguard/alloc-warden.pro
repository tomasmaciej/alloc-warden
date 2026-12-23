# Keep JNI entry points for AllocWarden native bindings.
-keep class io.github.tomasmaciej.allocwarden.NativeBridge {
    native <methods>;
}

# Keep callback interfaces and methods resolved from native JNI via FindClass/GetMethodID.
-keep interface io.github.tomasmaciej.allocwarden.NativeResourceAdapter {
    java.lang.Object load();
    void destroy(java.lang.Object);
}
-keepclassmembers class * implements io.github.tomasmaciej.allocwarden.NativeResourceAdapter {
    java.lang.Object load();
    void destroy(java.lang.Object);
}

-keep interface io.github.tomasmaciej.allocwarden.NativeCancellableResourceAdapter {
    java.lang.Object load(long);
    void destroy(java.lang.Object);
}
-keepclassmembers class * implements io.github.tomasmaciej.allocwarden.NativeCancellableResourceAdapter {
    java.lang.Object load(long);
    void destroy(java.lang.Object);
}

-keep interface io.github.tomasmaciej.allocwarden.NativeTaskCallback {
    int execute(java.lang.Object, long);
    void onComplete(int, int, int);
}
-keepclassmembers class * implements io.github.tomasmaciej.allocwarden.NativeTaskCallback {
    int execute(java.lang.Object, long);
    void onComplete(int, int, int);
}

-keep interface io.github.tomasmaciej.allocwarden.NativeMultiTaskCallback {
    int execute(java.lang.Object[], long);
    void onComplete(int, int, int);
}
-keepclassmembers class * implements io.github.tomasmaciej.allocwarden.NativeMultiTaskCallback {
    int execute(java.lang.Object[], long);
    void onComplete(int, int, int);
}

-keep interface io.github.tomasmaciej.allocwarden.NativeStopCallback {
    void onStop();
}
-keepclassmembers class * implements io.github.tomasmaciej.allocwarden.NativeStopCallback {
    void onStop();
}
