"""The publisher's 1-second report lines, if any, and the relay's receive drops over time."""
import glob,re,sys
for run in sys.argv[1:]:
    d=glob.glob(run+"/*/")[0]; print("==",run.split("bf3-")[-1]); L=[re.sub(r"\x1b\[[0-9;]*m","",l) for l in open(d+"relay.log",errors="replace") if "DPDK drops" in l]
    print("  drops",[(l[14:19],int(re.search(r"rx_inbox_full=(\d+)",l)[1])) for l in L])
