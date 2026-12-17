# Bash login shells use the same bridge as busyterm and interactive .bashrc.
if [ -n "${BASH_VERSION-}" ] && [ -r /system/resources/environment/bash.sh ]; then
    . /system/resources/environment/bash.sh
fi
