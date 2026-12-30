# Source this file. It is the host counterpart of esp-idf/export.sh: after it,
# "hidf build" and "hidf run" build and run the firmware on this computer.
if [ -n "${ZSH_VERSION:-}" ]; then
    _sim_host="$(cd "$(dirname "${(%):-%x}")" && pwd)"
else
    _sim_host="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi
if ! command -v idf.py >/dev/null; then
    . "${IDF_PATH:-$HOME/projects/esp/esp-idf}/export.sh" >/dev/null || return 1
fi
case ":$PATH:" in
    *":$_sim_host/bin:"*) ;;
    *) export PATH="$_sim_host/bin:$PATH" ;;
esac
unset _sim_host
echo "audioHub host environment: hidf build, hidf run, simctl --help"
