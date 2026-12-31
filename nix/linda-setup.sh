#!@shell@
# SPDX-License-Identifier: MIT
# Adds the @title@ synthesizer add-on to Linda for yourself, or removes it.
set -eu
PATH=@coreutils@/bin:$PATH
to=$HOME/.config/linda/addons/@addon@
mark=$to/.from-@command@-linda-setup
case ${1-} in
"" | --remove) ;;
*) echo "usage: @command@-linda-setup [--remove]"; [ "$1" = --help ] && exit 0; exit 2 ;;
esac
if [ -e "$to" ] && [ ! -e "$mark" ]; then
  echo "Linda has a @title@ add-on that this command did not install. Nothing was changed." >&2
  echo "Remove it in Linda's add-on store first." >&2
  exit 1
fi
rm -rf "$to"
if [ "${1-}" = --remove ]; then
  echo "@title@ is removed from Linda. It goes when Linda is restarted."
  exit 0
fi
mkdir -p "${to%/*}"
cp -r --no-preserve=mode,ownership "@out@/share/linda/addons/@addon@" "$to"
: > "$mark"
echo "@title@ is in Linda. Restart Linda, then choose it in the synthesizer dialog."
