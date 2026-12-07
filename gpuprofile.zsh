#compdef gpuprofile

local curcontext=$curcontext state line
local -a commands

commands=(
	'status:show mode, detection and sync state'
	'mode:set and save the mode'
	'once:stage a mode until the next refresh or reboot'
	'refresh:re-decide from the saved config'
	'restart:restart the display manager'
	'drm-devices:print the GPU device list for a Wayland compositor'
)

_arguments -C -s \
	'(- *)--help[print help and exit]' \
	'(- *)--version[print version and exit]' \
	'--config=[use a different configuration file]:file:_files' \
	'--dry-run[with refresh, change nothing]' \
	'--porcelain[with status, print key=value lines]' \
	'--verbose[explain each step on stderr]' \
	'1:command:->command' \
	'*::argument:->args'

case $state in
command)
	_describe -t commands command commands
	;;
args)
	case $line[1] in
	mode) _arguments '1:mode:(hybrid auto dgpu)' ;;
	once) _arguments '1:mode:(hybrid dgpu)' ;;
	esac
	;;
esac
