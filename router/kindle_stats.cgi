#!/bin/sh
# Minimal read-only stats endpoint for the Kindle WiFi dashboard.
# Served by uhttpd at /cgi-bin/kindle-stats on the gateway and switch.

echo "Content-Type: text/plain"
echo "Cache-Control: no-cache"
echo ""

echo "TS $(date +%s 2>/dev/null)"

BOARD=$(ubus call system board 2>/dev/null)
echo "BOARD_MODEL $(echo "$BOARD" | jsonfilter -e '@.model' 2>/dev/null)"
echo "BOARD_VERSION $(echo "$BOARD" | jsonfilter -e '@.release.version' 2>/dev/null)"
echo "BOARD_REVISION $(echo "$BOARD" | jsonfilter -e '@.release.revision' 2>/dev/null)"
echo "BOARD_KERNEL $(echo "$BOARD" | jsonfilter -e '@.kernel' 2>/dev/null)"

SYS=$(ubus call system info 2>/dev/null)
echo "SYS_UPTIME $(echo "$SYS" | jsonfilter -e '@.uptime' 2>/dev/null)"
echo "SYS_LOAD $(echo "$SYS" | jsonfilter -e '@.load[0]' 2>/dev/null) $(echo "$SYS" | jsonfilter -e '@.load[1]' 2>/dev/null) $(echo "$SYS" | jsonfilter -e '@.load[2]' 2>/dev/null)"
echo "SYS_MEM $(echo "$SYS" | jsonfilter -e '@.memory.total' 2>/dev/null) $(echo "$SYS" | jsonfilter -e '@.memory.available' 2>/dev/null)"
echo "SYS_ROOT $(echo "$SYS" | jsonfilter -e '@.root.total' 2>/dev/null) $(echo "$SYS" | jsonfilter -e '@.root.used' 2>/dev/null)"
echo "SYS_TMP $(echo "$SYS" | jsonfilter -e '@.tmp.total' 2>/dev/null) $(echo "$SYS" | jsonfilter -e '@.tmp.used' 2>/dev/null)"

T=$(cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null)
[ -n "$T" ] && echo "TEMP $T"

echo "CONN $(cat /proc/sys/net/netfilter/nf_conntrack_count 2>/dev/null || echo 0) $(cat /proc/sys/net/netfilter/nf_conntrack_max 2>/dev/null || echo 0)"

sed -n '3,$p' /proc/net/dev | sed 's/^[ \t]*//; s/[ \t][ \t]*/ /g' | awk '{split($1,a,":"); if (NF>=10) print "NETDEV " a[1] " " $2 " " $10}'

for iface in $(ubus list 'network.interface.*' 2>/dev/null | sed 's/^network\.interface\.//'); do
	ST=$(ubus call network.interface.$iface status 2>/dev/null)
	UP=$(echo "$ST" | jsonfilter -e '@.up' 2>/dev/null)
	[ "$UP" = "true" ] && UP=1 || UP=0
	DEV=$(echo "$ST" | jsonfilter -e '@.l3_device' 2>/dev/null)
	PROTO=$(echo "$ST" | jsonfilter -e '@.proto' 2>/dev/null)
	ADDR=$(echo "$ST" | jsonfilter -e '@["ipv4-address"][0].address' 2>/dev/null)
	MASK=$(echo "$ST" | jsonfilter -e '@["ipv4-address"][0].mask' 2>/dev/null)
	UPT=$(echo "$ST" | jsonfilter -e '@.uptime' 2>/dev/null)
	V4=""
	[ -n "$ADDR" ] && V4="${ADDR}${MASK:+/$MASK}"
	echo "IFACE $iface $UP ${DEV:--} ${PROTO:--} ${V4:--} ${UPT:-0}"
done

mwan3 status 2>/dev/null | awk '
/^ interface / { if ($4=="online" || $4=="offline") print "MWAN " $2 " " $4; next }
/^Current ipv4 policies:/ { sec=1; pol=""; next }
/^Current ipv6 policies:/ { sec=0; next }
sec && /^[^ \t].*:$/ { pol=substr($0,1,length($0)-1); next }
sec && pol=="load_balancing" && /^[ \t]/ {
	line=$0; sub(/^[ \t]+/,"",line); sub(/[ \t(].*/,"",line);
	if (line!="") print "POLICY_LB " line
}
'

awk 'NF>=4 {print "LEASE " $2 " " $3 " " $4}' /tmp/dhcp.leases 2>/dev/null

for d in $(iw dev 2>/dev/null | awk '/^[ \t]*Interface/{print $2}'); do
	[ -n "$d" ] || continue
	S=$(iw dev "$d" station dump 2>/dev/null | grep -c '^Station')
	echo "WIFI $d $S"
	case "$d" in
	*-ap*)
		INFO=$(iw dev "$d" info 2>/dev/null)
		SSID=$(echo "$INFO" | sed -n 's/^[ \t]*ssid //p' | head -n1)
		CH=$(echo "$INFO" | sed -n 's/.*channel \([0-9][0-9]*\).*/\1/p' | head -n1)
		echo "AP_SSID $SSID"
		[ -n "$CH" ] && echo "AP_CH $CH"
		;;
	esac
done

for d in wan lan1 lan2 lan3 lan4; do
	[ -e /sys/class/net/$d ] || continue
	STATE=$(cat /sys/class/net/$d/operstate 2>/dev/null)
	CARRIER=$(cat /sys/class/net/$d/carrier 2>/dev/null)
	SPEED=$(cat /sys/class/net/$d/speed 2>/dev/null)
	echo "PORT $d ${STATE:--} ${CARRIER:--} ${SPEED:--1}"
done
echo "END"
