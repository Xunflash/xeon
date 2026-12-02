xeon(1)

# NAME

xeon - a Vulkan-accelerated Wayland stacking compositor

# SYNOPSIS

*xeon* [options...]

# DESCRIPTION

*xeon* is a wlroots-based Wayland stacking compositor forked from labwc 0.20.3,
extending it with a hot-reloadable C plugin system and a native Vulkan 1.1
visual effects plugin (*libxeon-fx.so*) providing Dual Kawase frosted blur,
Liquid Glass refraction, all-4-corner analytical SDF rounding, Gaussian drop
shadows, 120 Hz spring window animations, and a Deck Carousel window switcher.

# OPTIONS

*-c, --config* <file>
	Specify a config file with path.

*-C, --config-dir* <dir>
	Specify a config directory.

*-d, --debug*
	Enable full logging, including debug information.

*-e, --exit*
	Exit the running compositor instance (sends SIGTERM to $XEON_PID).

*-h, --help*
	Show help message and quit.

*-m, --merge-config*
	Merge user config files and themes across XDG Base Directories.

*-r, --reconfigure*
	Reload configuration and hot-reload plugins (sends SIGHUP to $XEON_PID).

*-s, --startup* <command>
	Run command on startup.

*-S, --session* <command>
	Run command on startup and terminate when it exits.

*-t, --title* <fmtstr>
	Specify window title format when running nested.

*-v, --version*
	Show version number and quit.

*-V, --verbose*
	Enable more verbose logging.

# CONFIGURATION

Xeon reads Openbox-compatible XML configuration from *~/.config/xeon/rc.xml*
and automatically falls back to *~/.config/labwc/rc.xml* when present.

To enable the built-in Vulkan effects plugin, set *WLR_RENDERER=vulkan* and
add a *<plugins>* block to *rc.xml*. See *PLUGINS.md* for the complete option
reference and plugin ABI documentation.

# ENVIRONMENT

*WLR_RENDERER*
	Set to *vulkan* to enable *libxeon-fx.so* GPU effects.

*XEON_PLUGIN_DIR*
	Additional directory searched first when resolving plugins by name.

*XEON_FX_PROFILE*
	Set to *1* to log per-second hardware GPU timestamp and CPU frame metrics.

*XEON_PID*, *XEON_VER*
	Exported to child processes with the compositor PID and version
	(compatible *LABWC_PID* and *LABWC_VER* are also exported).

# LICENSE

Licensed under GPL-2.0-only. Based on labwc 0.20.3.
