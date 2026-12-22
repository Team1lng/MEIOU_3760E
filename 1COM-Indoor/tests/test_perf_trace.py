#!/usr/bin/env python3
"""Exercise timing with real blocking/CPU work and unavailable target clocks."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REAL = r'''
#include <assert.h>
#include <unistd.h>
#include "perf_trace.h"
int main(void) {
    perf_trace_stamp p[3];
    p[0] = perf_trace_now();
    usleep(30000);
    p[1] = perf_trace_now();
    assert(perf_trace_us(p[0].wall_ns,p[1].wall_ns)>=25000);
    assert(perf_trace_us(p[0].cpu_ns,p[1].cpu_ns)>=0);
    assert(perf_trace_us(p[0].wall_ns,p[1].wall_ns)-perf_trace_us(p[0].cpu_ns,p[1].cpu_ns)>=20000);
    volatile unsigned long n=0;
    do { for(int i=0;i<10000;i++)n+=i; p[2]=perf_trace_now(); }
    while(perf_trace_us(p[1].cpu_ns,p[2].cpu_ns)<20000);
    assert(perf_trace_us(p[1].wall_ns,p[2].wall_ns)>=19000);
    const char *labels[]={"blocked","compute"};
    perf_trace_report("host",labels,p,2);
    assert(perf_trace_us(1999999000LL,2000001000LL)==2);
    assert(perf_trace_us(-1,2000)==-1);
    assert(perf_trace_us(2000,-1)==-1);
    assert(perf_trace_us(2000,1000)==-1);
    return 0;
}
'''
FAULT = r'''
#include <assert.h>
#include <errno.h>
#include <time.h>
static int failure;
static int fake_clock_gettime(clockid_t id,struct timespec *out) {
    if ((failure==1 && id==CLOCK_THREAD_CPUTIME_ID)||failure==2){errno=EINVAL;return -1;}
    out->tv_sec=5;out->tv_nsec=123000;return 0;
}
#define clock_gettime fake_clock_gettime
#ifdef NO_THREAD_CLOCK
#undef CLOCK_THREAD_CPUTIME_ID
#endif
#include "perf_trace.h"
int main(void){
    errno=EBUSY; failure=1;perf_trace_stamp p[2]={perf_trace_now(),perf_trace_now()};
    assert(errno==EBUSY && p[0].wall_ns==5000123000LL && p[0].cpu_ns==-1);
    const char *labels[]={"unavailable"};perf_trace_report("fault",labels,p,1);
    assert(errno==EBUSY);
    failure=2;p[1]=perf_trace_now();assert(p[1].wall_ns==-1 && p[1].cpu_ns==-1);
    perf_trace_report("all-failed",labels,p,1);
    return 0;
}
'''

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sanitize',action='store_true');args=parser.parse_args()
    flags=[os.environ.get('HOST_CC','cc'),'-std=gnu11','-O1','-Wall','-Wextra','-Werror',
           '-I'+str(ROOT/'src/include/api')]
    if args.sanitize: flags+=['-fsanitize=address,undefined','-fno-omit-frame-pointer','-no-pie']
    with tempfile.TemporaryDirectory(prefix='meiou-perf-trace-') as tmp:
        for name,code,extra in [('real',REAL,[]),('fault',FAULT,[]),('no-cpu-clock',FAULT,['-DNO_THREAD_CLOCK'])]:
            src=Path(tmp)/(name+'.c');exe=Path(tmp)/name;src.write_text(code)
            subprocess.run(flags+extra+[str(src),'-o',str(exe)],check=True)
            out=subprocess.check_output([str(exe)],text=True,timeout=10)
            if name!='real':
                assert 'unavailable=0/-1' in out and 'unavailable=-1/-1' in out, out
            print(out,end='');print('PASS',name)
if __name__=='__main__':main()
