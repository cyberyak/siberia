import subprocess, sys
r = subprocess.run(sys.argv[1:], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=240)
print(r.stdout[-3000:])
print("exit", r.returncode)
