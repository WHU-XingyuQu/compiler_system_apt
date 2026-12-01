"""Independent, self-authored backend checks; these are not course test scores."""

import argparse
import json
from pathlib import Path
import re
import shutil

from check_codegen import checked, run


def cases():
    yield "short_circuit", """
int mark(int x) { putint(x); return x; }
int main() {
    int a = 0 && mark(7);
    int b = 1 || mark(8);
    int c = 0 && (1 / 0);
    int d = getint();
    if (d != 0 && 12 / d > 1) putint(3);
    putint(a + b + c);
    return 0;
}
""", [b"0\n", b"3\n"]
    yield "recursion_and_calls", """
int fib(int n) { if (n < 2) return n; return fib(n-1) + fib(n-2); }
int tail(int n, int x, int y) { if (n == 0) return x-y; return tail(n-1, y+1, x-2); }
int main() { int n=getint(); putint(fib(n)); putint(tail(500, 71, -23)); return fib(9); }
""", [b"10\n"]
    yield "scopes_and_loops", """
int main() {
    int i=0; int total=0;
    while (i<12) {
        i=i+1; if (i==3) continue;
        int j=0;
        while (j<7) { j=j+1; if (j==5) break; total=total+i*j; }
        { int i=100; total=total+i; }
    }
    putint(total); return total%256;
}
""", [b""]
    yield "linear_expressions_and_mutation", """
int main() {
    int a=getint(); int b=getint(); int i=0; int total=0;
    while (i<17) {
        int old=a*17+b*3+19;
        a=a+1;
        int fresh=a*23+b*7+29;
        int shared=a+b*2;
        total=total+old+fresh-(a*7+b*3+11)+shared+shared;
        b=b-2; i=i+1;
    }
    putint(total); return total%256;
}
""", [b"3 -7\n", b"-23 41\n"]
    yield "linear_cancellation", """
int main() {
    int a=getint(); int b=getint();
    int x=(a*13+b*7+19)+(a*23+b*3+29)-(a*36+b*10+48);
    int y=(a+b*3)-(a+b*7)+(b*4);
    putint(x); putint(y); return x+y;
}
""", [b"17 -31\n", b"-43 29\n"]
    yield "linear_word_overflow", """
int main() {
    int a=getint(); int b=getint();
    int x=(a*2147483647+b*7+19)+(a*17+b*3+29)-(a*23+b*10+11);
    putint(x); return 0;
}
""", [b"2147483647 -2147483648\n", b"-2147483648 2147483647\n", b"-1 1\n", b"0 0\n"]
    divisors = [-2147483648, -65521, -1024, -33, -32, -31, -7, -3, -2, 1, 2, 3, 7, 31, 32, 33, 1024, 65521]
    operations = "\n".join(f"putint(x / ({d})); putint(x % ({d}));" for d in divisors)
    inputs = [-2147483648, -2147483647, -123456789, -65521, -33, -1, 0, 1, 33, 65521, 123456789, 2147483646, 2147483647]
    yield "signed_division", "int main() { int x=getint();\n"+operations+"\nreturn 0; }", [f"{x}\n".encode() for x in inputs]
    count = 280
    parameters = ",".join(f"int p{i}" for i in range(count))
    expression = "+".join(f"p{i}*{i+1}" for i in range(count))
    declarations = "\n".join(f"int v{i}=getint();" for i in range(count))
    arguments = ",".join(f"v{i}" for i in range(count))
    source = f"int many({parameters}) {{ return {expression}; }}\nint main() {{ {declarations}\nint r=many({arguments});putint(r);return r%256; }}"
    yield "large_frame_and_280_arguments", source, [(" ".join(str(i%17-8) for i in range(count))+"\n").encode()]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler",type=Path)
    parser.add_argument("--qemu",default="qemu-riscv64")
    parser.add_argument("--cc",default="riscv64-linux-gnu-gcc")
    parser.add_argument("--work",type=Path,default=Path("build-backend-edges"))
    args=parser.parse_args()
    args.compiler=args.compiler.resolve(); args.work=args.work.resolve();args.work.mkdir(parents=True,exist_ok=True)
    cc=shutil.which(args.cc);qemu=shutil.which(args.qemu)
    if not cc or not qemu:parser.error("cross GCC and QEMU are required")
    runtime=Path(__file__).resolve().parents[1]/"runtime/toyc.S"
    flags=["-march=rv64gc","-mabi=lp64d","-nostdlib","-static","-Wl,-e,_start"]
    native_runtime="int getint(void) { int x=0; scanf(\"%d\",&x);return x; }\nvoid putint(int x) { printf(\"%d\",x); }\n"
    records=[]
    for name,source,inputs in cases():
        directory=args.work/name;directory.mkdir(exist_ok=True)
        native_source=directory/"reference.c";native=directory/"reference"
        native_source.write_text("#include <stdio.h>\n"+native_runtime+source,encoding="utf-8")
        # Match the backend's explicit 32-bit word arithmetic in overflow tests.
        checked(["gcc","-O2","-fwrapv",str(native_source),"-o",str(native)])
        for optimize in [False,True]:
            generated,_=checked([str(args.compiler),"-asm",*(["-opt"] if optimize else [])],data=source.encode())
            assembly=directory/("opt.s" if optimize else "baseline.s");assembly.write_bytes(generated.stdout)
            binary=assembly.with_suffix("")
            checked([cc,*flags,str(assembly),str(runtime),"-o",str(binary)])
            for index,data in enumerate(inputs):
                expected,_=run([str(native)],data=data)
                actual,_=run([qemu,str(binary)],data=data)
                passed=expected.stdout==actual.stdout and expected.returncode==actual.returncode and not actual.stderr and not generated.stderr
                records.append({"case":name,"optimize":optimize,"input_index":index,"passed":passed,
                                "expected_stdout":expected.stdout.decode(),"actual_stdout":actual.stdout.decode(),
                                "expected_exit":expected.returncode,"actual_exit":actual.returncode})
                print(f"{'PASS' if passed else 'FAIL'} {name} opt={optimize} input={index}",flush=True)
    # Check interoperability in both directions, not merely two matching ToyC functions.
    count=12
    parameters=",".join(f"int p{i}" for i in range(count));arguments=",".join(str(i-5) for i in range(count))
    recursive_arguments=",".join(["-5",*[f"p{i}" for i in range(1,count)]])
    # The first inline expansion still contains a recursive external call. This
    # lets the optimized caller exercise GCC's ABI rather than inline it away.
    definition=(f"int abi({parameters}) {{ if(p0==123456) return abi({recursive_arguments}); return "
                +"+".join(f"p{i}*{i+1}" for i in range(count))+"; }\n")
    initial_arguments=",".join(["123456",*[str(i-5) for i in range(1,count)]])
    caller=f"int main() {{ int x=abi({initial_arguments});putint(x);return x; }}\n"
    expected= sum((i-5)*(i+1) for i in range(count))
    for optimize in [False,True]:
        generated,_=checked([str(args.compiler),"-asm",*(["-opt"] if optimize else [])],data=(definition+caller).encode())
        text=generated.stdout.decode()
        for direction in ["gcc_calls_toyc","toyc_calls_gcc"]:
            directory=args.work/f"abi-{direction}-{optimize}";directory.mkdir(exist_ok=True)
            if direction=="gcc_calls_toyc":
                assembly_text=re.sub(r"\.globl main\n.*?\.size main, \.\-main\n","",text,flags=re.S)
                c_source=f"void putint(int); int abi({parameters});\n"+caller
            else:
                assembly_text=re.sub(r"\.globl abi\n.*?\.size abi, \.\-abi\n","",text,flags=re.S)
                if not re.search(r"\bcall\s+abi\b",assembly_text):
                    raise RuntimeError("ABI test caller did not retain its external call")
                c_source=definition
            assembly=directory/"program.s";assembly.write_text(assembly_text,encoding="utf-8")
            external=directory/"external.c";external.write_text(c_source,encoding="utf-8")
            binary=directory/"program"
            checked([cc,*flags,"-O2",str(assembly),str(external),str(runtime),"-o",str(binary)])
            actual,_=run([qemu,str(binary)])
            passed=actual.stdout==str(expected).encode() and actual.returncode==expected%256 and not actual.stderr
            records.append({"case":direction,"optimize":optimize,"passed":passed})
            print(f"{'PASS' if passed else 'FAIL'} {direction} opt={optimize}",flush=True)
    passed=sum(r["passed"] for r in records)
    report={"origin":"self-authored supplemental tests, not official course scores","passed":passed,"total":len(records),"records":records}
    (args.work/"report.json").write_text(json.dumps(report,ensure_ascii=False,indent=2),encoding="utf-8")
    print(f"Supplemental: {passed}/{len(records)}",flush=True)
    return 0 if passed==len(records) else 1


if __name__=="__main__":raise SystemExit(main())
