# mkloss.py ACK_TREE TREE...: add the loss injection and the loss test to throwaway trees
import sys,re
ack=sys.argv[1]
d=open(ack+"/quinn/src/runtime/dpdk.rs").read(); a=d.index("            // Throwaway: lose one packet"); 
b=d.index("                if (x >> 20) % drop == 0 {",a); b=d.index("\n            }\n",b)+len("\n            }\n")
dp=d[a:b]; after=d[b:b+120]
t=open(ack+"/quinn/src/tests.rs").read(); i=t.index("fn objects_under_loss"); i=t.rfind("\n\n",0,i); m=re.search(r"\n}\n",t[i:]); test=t[i:i+m.end()]
for r in sys.argv[2:]:
    p=r+"/quinn/src/runtime/dpdk.rs"; x=open(p).read(); assert x.count(after)==1,(x.count(after),after); open(p,"w").write(x.replace(after,dp+after))
    p=r+"/quinn/src/tests.rs"; open(p,"a").write(test)
    p=r+"/quinn/src/connection.rs"; x=open(p).read()
    s=x.index("fn send_now"); h,x=x[:s],x[s:]
    def sub(a,b):
        global x
        assert x.count(a)==1,(x.count(a),a); x=x.replace(a,b)
    sub("            let socket = &self.socket;\n",'''            let socket = &self.socket;
            static DROP: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
            let drop = *DROP.get_or_init(|| {
                std::env::var("QUINN_DROP_ONE_IN").map_or(0, |v| v.parse().unwrap())
            });
            let max = if drop > 0 { 1 } else { max };
''')
    c=open(ack+"/quinn/src/connection.rs").read(); c=c[c.index("fn send_now"):]
    k=c.index("while n < rest.len().min(max)"); e=c.index("                        ok &= socket",k); body=c[k:e]
    k2=x.index("while n < rest.len().min(max)"); e2=x.index("                        ok &= socket",k2)
    x=x[:k2]+body+x[e2:]
    open(p,"w").write(h+x)
