#!/system/bin/sh
# Runs inside Magisk / Kitsune Magisk / KernelSU / SukiSU / APatch installers.
SKIPUNZIP=0
ui_print "- CODM Blocky Textures + GPU Spoof (merged)"
ui_print "- Needs Zygisk (Magisk: Settings > Zygisk ON, or ZygiskNext on KernelSU/APatch)"
if [ "$ARCH" != "arm64" ] && [ -z "$KSU" ] && [ -z "$APATCH" ]; then
  abort "! Only arm64 phones are supported (this device: $ARCH)"
fi
if [ ! -f "$MODPATH/zygisk/arm64-v8a.so" ]; then
  abort "! zygisk/arm64-v8a.so is missing from this zip. Re-download the module."
fi
if [ ! -f "$MODPATH/orig/libcodm_tex.so" ]; then
  abort "! orig/libcodm_tex.so is missing from this zip. Re-download the module."
fi
ui_print "- GPU spoof: switch it on in the WebUI (GPU spoof card), then Apply."
ui_print "- Settings UI: KernelSU/SukiSU/APatch open it from the manager."
ui_print "  Magisk has no built-in WebUI: use KsuWebUI or MMRL to open this module's page."
ui_print "- Reboot, then open CODM once so the settings folder is created."
