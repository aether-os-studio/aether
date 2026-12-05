#!/bin/sh
set -eu
dev=$1
read -r endpoint < "$dev/aether_endpoint"
read -r number < "$dev/bInterfaceNumber"
case "$endpoint/$number" in
    usb/device/*/*/00) ;;
    *) exit 1 ;;
esac
mkdir /run/"${dev##*/}"  # duplicate instance is a failure
echo "$dev" >> /run/usb-starts
while [ -d "$dev" ]; do sleep 0.1; done
echo "$dev" >> /run/usb-stops
