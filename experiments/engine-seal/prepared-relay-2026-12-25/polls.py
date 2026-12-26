import sys
for r in sys.argv[1:]:
    p=r+"/quinn/src/connection.rs"; t=open(p).read()
    a='        let conn = &mut *self.conn.state.lock("poll");\n'; assert t.count(a)==1
    t=t.replace(a,a+"        POLLS.fetch_add(1, std::sync::atomic::Ordering::Relaxed);\n")+"\n#[allow(dead_code)]\npub(crate) static POLLS: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);\n"
    open(p,"w").write(t)
    p=r+"/quinn/src/tests.rs"; t=open(p).read()
    t=t.replace('"RESULT n {} lost {lost} p50','"RESULT polls {} n {} lost {lost} p50').replace('max {}",\n        late.len(),','max {}",\n        crate::connection::POLLS.load(std::sync::atomic::Ordering::Relaxed),\n        late.len(),')
    open(p,"w").write(t)
