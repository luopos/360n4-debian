#!/bin/sh
# One-shot RNDIS+ACM switch with a revert watchdog. Keeps ttyGS0 available.
A=/sys/class/android_usb/android0
L=/root/rndis_up.log
: > "$L"
log() { echo "$(date +%H:%M:%S) $*" >> "$L"; sync; }
revert() {
    log "revert to ACM"
    echo 0 > "$A/enable"
    sleep 1
    echo 0E8D > "$A/idVendor"
    echo 2007 > "$A/idProduct"
    echo 1 > "$A/f_acm/instances"
    echo acm > "$A/functions"
    echo 2 > "$A/bDeviceClass"
    echo 1 > "$A/enable"
    log "reverted functions=$(cat "$A/functions") state=$(cat "$A/state" 2>&1)"
}
log "start enable=$(cat "$A/enable") state=$(cat "$A/state") functions=$(cat "$A/functions") pid=$(cat "$A/idProduct") bdc=$(cat "$A/bDeviceClass")"
rm -f /root/rndis_ok
( sleep 90; [ -e /root/rndis_ok ] || revert ) >/dev/null 2>&1 < /dev/null &
watch=$!
log "step1 disable"
echo 0 > "$A/enable"
sleep 2
log "after disable enable=$(cat "$A/enable") state=$(cat "$A/state" 2>&1)"
log "step2 attrs"
echo 0E8D > "$A/idVendor"
echo 2011 > "$A/idProduct"
echo 1 > "$A/f_acm/instances"
echo 0 > "$A/bDeviceClass"
echo 1 > "$A/f_rndis/wceis"
echo MediaTek > "$A/f_rndis/manufacturer"
echo 0E8D > "$A/f_rndis/vendorID"
log "step3 functions=rndis,acm"
echo rndis,acm > "$A/functions"
sleep 1
got=$(cat "$A/functions" 2>&1)
log "functions=$got bdc=$(cat "$A/bDeviceClass") wceis=$(cat "$A/f_rndis/wceis")"
if [ "$got" != "rndis,acm" ]; then
    log "functions write did not stick -> revert"
    kill "$watch" 2>/dev/null
    revert
    exit 1
fi
log "step4 enable=1"
echo 1 > "$A/enable"
sleep 2
log "after enable enable=$(cat "$A/enable" 2>&1) state=$(cat "$A/state" 2>&1) functions=$(cat "$A/functions" 2>&1) pid=$(cat "$A/idProduct")"
log "net=$(ls /sys/class/net 2>&1 | tr '\n' ' ')"
# Configure if rndis0 exists
i=0
while [ $i -lt 15 ]; do
    if [ -d /sys/class/net/rndis0 ]; then
        ip link set rndis0 up 2>/dev/null
        ip addr add 192.168.42.1/24 dev rndis0 2>/dev/null
        ip route replace default via 192.168.42.2 dev rndis0 2>/dev/null
        printf 'nameserver 223.5.5.5\nnameserver 119.29.29.29\n' > /etc/resolv.conf
        log "rndis0 ready: $(ip -4 addr show rndis0 2>&1 | tr '\n' ' ')"
        touch /root/rndis_ok
        log "rndis_ok created"
        break
    fi
    sleep 1
    i=$((i+1))
done
log "DONE"
