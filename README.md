# wayland-android-wlegl

LD_PRELOAD library injecting android_wlegl into gnome-shell's Wayland display,
enabling apps to render on GNOME Shell.

Only activates inside gnome-shell (checks /proc/self/exe).

## Build
    make
    sudo make install

## Debug
    G_MESSAGES_DEBUG=all
