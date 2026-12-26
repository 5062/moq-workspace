cd ~/prep-relay; export NIX_CONFIG='extra-experimental-features = nix-command flakes'
nix develop --command bash -c 'O=$(nix build --no-link --print-out-paths nixpkgs#openssl.dev); L=$(nix build --no-link --print-out-paths nixpkgs#openssl.out); cd eng && clang -w -O2 -g eng.c ../deps/quinn/quinn/dpdk/shim.c engine-dump.c -I$O/include -L$L/lib -Wl,-rpath,$L/lib $(pkg-config --cflags --libs libdpdk libmlx5 libibverbs) -lrte_net_ring -lcrypto -o eng-dump' 2>&1 | grep error:
V=/sys/class/net/en3f0pf0sf0/statistics/rx_packets
C="$HOME/moq-caps/setpriv --inh-caps +net_raw,+net_admin,+ipc_lock,+sys_rawio --ambient-caps +net_raw,+net_admin,+ipc_lock,+sys_rawio --"
x=$(cat $V); HOLD=1 WIRE=1 $C eng/eng-dump -l 15 -a auxiliary:mlx5_core.sf.2 --in-memory 2>&1 | grep -v EAL & sleep 5; echo "ours left: $(($(cat $V)-x))"
x=$(cat $V); $C eng/raw mlx5_2 td; sleep 1; echo "raw beside DPDK left: $(($(cat $V)-x))"; wait
