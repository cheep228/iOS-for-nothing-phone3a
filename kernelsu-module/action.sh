#!/system/bin/sh
# KernelSU/SukiSu "Action" button: reboot into iOS (dual boot), or into
# fastboot for `fastboot boot` from the PC if the dual boot is not installed.
MODDIR=${0%/*}
if sh "$MODDIR/common.sh" status | grep -q '^dual=1'; then
	echo "Перезагрузка в iOS. Выход: держать питание ~15 с — вернётся Android."
	sh "$MODDIR/common.sh" ios
else
	echo "Дуалбут не установлен (WebUI → «Установить дуалбут»)."
	echo "Пока что: перезагрузка в fastboot, на ПК boot-ios.cmd."
	sh "$MODDIR/common.sh" fastboot
fi
