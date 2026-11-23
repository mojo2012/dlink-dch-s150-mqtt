#!/bin/sh
# udhcpc-Skript fuer den WLAN-Client (ath1)
case "$1" in
  deconfig)
    ifconfig $interface 0.0.0.0
    ;;
  bound|renew)
    ifconfig $interface $ip netmask ${subnet:-255.255.255.0}
    if [ -n "$router" ]; then
      while route del default gw 0.0.0.0 dev $interface 2>/dev/null; do :; done
      for r in $router; do route add default gw $r dev $interface; break; done
    fi
    : > /etc/resolv.conf
    for d in $dns; do echo "nameserver $d" >> /etc/resolv.conf; done
    logger -t mod_dhcp "$1 $interface $ip gw $router dns $dns" 2>/dev/null
    ;;
esac
exit 0
