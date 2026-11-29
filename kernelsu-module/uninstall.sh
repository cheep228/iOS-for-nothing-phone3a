#!/system/bin/sh
# Removing the module: put the stock boot (and recovery) back. GPT is never touched.
MODDIR=${0%/*}
sh "$MODDIR/common.sh" restore
sh "$MODDIR/common.sh" remove
