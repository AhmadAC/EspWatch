#!/usr/bin/env bash
# Run from the root of your EspWatch repo (the folder that contains .github/).
# Usage: bash apply_fix.sh
set -e
P="ESP32-S3-Touch-AMOLED-2.06/Smartwatch_OS"
[ -d "$P" ] || { echo "Run this from the EspWatch repo root"; exit 1; }

# 1) Committed sdkconfig.defaults
if [ -f "$P/sdkconfig.defaults" ]; then
  sed -i 's/\r$//' "$P/sdkconfig.defaults"
  [ -n "$(tail -c1 "$P/sdkconfig.defaults")" ] && echo >> "$P/sdkconfig.defaults"
  for opt in CONFIG_LV_FONT_MONTSERRAT_14 CONFIG_LV_FONT_MONTSERRAT_20 CONFIG_LV_FONT_MONTSERRAT_32; do
    grep -q "^$opt=" "$P/sdkconfig.defaults" || echo "$opt=y" >> "$P/sdkconfig.defaults"
  done
else
  cp "$(dirname "$0")/$P/sdkconfig.defaults" "$P/sdkconfig.defaults"
fi

# 2) CI workflow: append the font options next to the BT ones
W=".github/workflows/check.yml"
if ! grep -q "CONFIG_LV_FONT_MONTSERRAT_20" "$W"; then
  sed -i 's/^\( *\)CONFIG_BT_NIMBLE_GATT_SERVICE=y$/&\n\1CONFIG_LV_FONT_MONTSERRAT_20=y\n\1CONFIG_LV_FONT_MONTSERRAT_32=y/' "$W"
fi

# 3) Local builds: stale generated sdkconfig would ignore the new defaults
rm -f "$P/sdkconfig" "$P/sdkconfig.old"
echo "Done. Commit and push, or run: cd $P && idf.py set-target esp32s3 && idf.py build"
