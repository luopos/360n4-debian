#!/bin/sh
# Run a command on the phone over the RNDIS/SSH control channel.
KEY="${N4_SSH_KEY:-$HOME/.ssh/id_ed25519}"
HOST="${N4_HOST:-192.168.42.1}"
exec ssh -i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
     -o ConnectTimeout=10 -o LogLevel=ERROR "root@$HOST" "$@"
