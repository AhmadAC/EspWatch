# Fix: lv_font_montserrat_20 / _32 undeclared (ui_app.c)

Cause: LVGL only compiles Montserrat sizes enabled in its config. ui_app.c uses
sizes 20 and 32, which weren't enabled.

Files in this package (same paths as your repo; copy over it):
- .github/workflows/check.yml  - adds CONFIG_LV_FONT_MONTSERRAT_20/32 to the defaults the CI appends
- ESP32-S3-Touch-AMOLED-2.06/Smartwatch_OS/sdkconfig.defaults - permanent defaults (BT + fonts)
- apply_fix.sh - applies the same changes to an existing repo (idempotent)

Either copy the files over your repo, or run `bash apply_fix.sh` from the repo root.
Then commit and push.
