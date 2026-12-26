cd ~/prep-relay; export NIX_CONFIG='extra-experimental-features = nix-command flakes'
nix develop --command bash -c 'cd eng && clang -O1 raw.c $(pkg-config --cflags --libs libmlx5 libibverbs) -o raw' 2>&1 | grep error
devlink dev eswitch show pci/0000:03:00.0; devlink dev | head
V=/sys/class/net/en3f0pf0sf0/statistics/rx_packets
for a in "mlx5_2" "mlx5_2 td"; do x=$(cat $V); ~/moq-caps/setpriv --inh-caps +net_raw --ambient-caps +net_raw -- ./eng/raw $a; sleep 1; echo "[$a] left: $(($(cat $V)-x))"; done
