# hwt530-board.sh DIR (on the board, /tmp/mesa holding sgx_hwt530 and the SGX530 Mesa): each DIR/*.w
# from hwt530.py prep as the test program of sgx_hwt530, one process each; prints "<file> O0 <hex>"
# (" reset" when the GPU reset) or "<file> NONE"
cd /tmp/mesa; export LD_LIBRARY_PATH=/tmp/mesa/lib EGL_PLATFORM=surfaceless
for f in "$1"/*.w; do
	o=$(SGX_HT_HWT=$f ./sgx_hwt530 2>&1)
	r=$(echo "$o" | grep -c 'GPU reset')
	v=$(echo "$o" | grep '^O0' | head -1)
	n=$(basename $f)
	if [ -n "$v" ]; then echo "$n $v$([ $r -gt 0 ] && echo ' reset')"; else echo "$n NONE"; fi
done
