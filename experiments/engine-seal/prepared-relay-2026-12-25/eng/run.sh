cd ~/prep-relay; export NIX_CONFIG='extra-experimental-features = nix-command flakes'
nix develop --command bash -c 'O=$(nix build --no-link --print-out-paths nixpkgs#openssl.dev); L=$(nix build --no-link --print-out-paths nixpkgs#openssl.out); cd eng && rm -f eng; clang -w -O2 -g eng.c ../deps/quinn/quinn/dpdk/shim.c ../deps/quinn/quinn/dpdk/engine.c -I$O/include -L$L/lib -Wl,-rpath,$L/lib $(pkg-config --cflags --libs libdpdk libmlx5 libibverbs) -lrte_net_ring -lcrypto -o eng' 2>&1 | grep error:
C="$HOME/moq-caps/setpriv --inh-caps +net_raw,+net_admin,+ipc_lock,+sys_rawio --ambient-caps +net_raw,+net_admin,+ipc_lock,+sys_rawio --"
WIRE=1 $C eng/eng -l 15 -a auxiliary:mlx5_core.sf.2 --in-memory
