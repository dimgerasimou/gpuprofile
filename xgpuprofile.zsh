#compdef xgpuprofile

_arguments -S \
	'(- *)--help[print help and exit]' \
	'(- *)--version[print version and exit]' \
	'(--mode --once --refresh --restart-x --drm-devices)--status[show mode, detection and sync state]' \
	'(--status --once --refresh --restart-x --drm-devices)--mode=[set and save the mode]:mode:(hybrid auto dgpu)' \
	'(--status --mode --refresh --restart-x --drm-devices)--once=[stage a mode for this session only]:mode:(hybrid dgpu)' \
	'(--status --mode --once --restart-x --drm-devices)--refresh[re-decide from the saved config]' \
	'(--status --mode --once --refresh --drm-devices)--restart-x[restart the display manager]' \
	'(--status --mode --once --refresh --restart-x)--drm-devices[print the GPU device list for a Wayland compositor]' \
	'--config=[use a different configuration file]:file:_files' \
	'--dry-run[with --refresh, change nothing]' \
	'--verbose[explain each step on stderr]'
