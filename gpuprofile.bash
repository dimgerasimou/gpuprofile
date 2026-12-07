# bash completion for gpuprofile

_gpuprofile()
{
	local cur prev w i cmd=
	local commands="status mode once refresh restart drm-devices"
	local opts="--config --verbose --version --help"

	cur=${COMP_WORDS[COMP_CWORD]}
	prev=${COMP_WORDS[COMP_CWORD-1]}

	# --opt=value splits into three words because '=' is a wordbreak.
	if [[ $cur == = ]]; then
		cur=
	elif [[ $prev == = ]]; then
		prev=${COMP_WORDS[COMP_CWORD-2]}
	fi

	case $prev in
	mode)
		COMPREPLY=($(compgen -W "hybrid auto dgpu" -- "$cur"))
		return ;;
	once)
		COMPREPLY=($(compgen -W "hybrid dgpu" -- "$cur"))
		return ;;
	--config)
		COMPREPLY=($(compgen -f -- "$cur"))
		compopt -o filenames 2>/dev/null
		return ;;
	esac

	for ((i = 1; i < COMP_CWORD; i++)); do
		w=${COMP_WORDS[i]}
		case " $commands " in *" $w "*) cmd=$w; break ;; esac
	done

	case $cmd in
	refresh) opts+=" --dry-run" ;;
	status|"") opts+=" --porcelain" ;;
	esac

	if [[ -n $cmd || $cur == -* ]]; then
		COMPREPLY=($(compgen -W "$opts" -- "$cur"))
	else
		COMPREPLY=($(compgen -W "$commands" -- "$cur"))
	fi
}

complete -F _gpuprofile gpuprofile
