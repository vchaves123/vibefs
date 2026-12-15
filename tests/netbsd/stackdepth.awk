# Deepest static call chain of the Vibe FS kernel module, from the call graph
# files that gcc writes with -fcallgraph-info=su (one .ci per object).
#
#   awk -v limit=6144 -v top=3 -f stackdepth.awk dir/*.ci
#
# Each function counts the size of its frame (the "bytes (static)" of the
# graph); the chain of a function is its frame plus the deepest chain of the
# functions it calls. Calls through pointers are not in the graph, so the
# number is a lower bound for the core: the code that runs under the
# pointers (the I/O of the devices, the VFS above) is counted by the user of
# this number as a margin. Recursion cannot be followed to its depth: the
# functions that call each other in a cycle (a strongly connected component
# of the graph) count together, each of them once, so the number does not
# depend on the order in which the graph is walked and is never less than
# the chain of any one pass through the cycle. (A tree walk is bounded by
# the depth of the tree; this number counts one level of it, as it counts
# one call through a pointer.)
# Exit status 1 when the deepest chain is greater than limit.
#
# tests/netbsd/test_stackdepth.sh runs this script on graphs of which the
# answer is known.

function name_of(label,    n) {
	n = label
	sub(/\\n.*/, "", n)
	return n
}

# Tarjan's algorithm: the component of each function in comp[], the sum of
# the frames of the members of a component in csize[], the members in cmem[]
# (a list that starts with a blank) and their number in ncm[].
function scc(v,    i, n, l, w) {
	idx[v] = low[v] = ++cnt
	stk[++sp] = v
	ins[v] = 1
	n = split(adjl[v], l, " ")
	for (i = 1; i <= n; i++) {
		w = l[i]
		if (w == v)
			continue
		if (!(w in idx)) {
			scc(w)
			if (low[w] < low[v])
				low[v] = low[w]
		} else if ((w in ins) && idx[w] < low[v])
			low[v] = idx[w]
	}
	if (low[v] == idx[v]) {
		nc++
		do {
			w = stk[sp--]
			delete ins[w]
			comp[w] = nc
			csize[nc] += (w in size ? size[w] : 0)
			cmem[nc] = cmem[nc] " " w
			ncm[nc]++
		} while (w != v)
	}
}

# The deepest chain that starts at component c: its frames plus the deepest
# chain of the components it calls (the components have no cycle).
function depth(c,    best, bestf, i, n, k, m, l, j, w, d) {
	if (c in memo)
		return memo[c]
	best = 0
	bestf = ""
	n = split(cmem[c], m, " ")
	for (j = 1; j <= n; j++) {
		k = split(adjl[m[j]], l, " ")
		for (i = 1; i <= k; i++) {
			w = l[i]
			if (comp[w] == c)
				continue
			d = depth(comp[w])
			if (d > best) {
				best = d
				bestf = w
			}
		}
	}
	cnext[c] = bestf
	memo[c] = csize[c] + best
	return memo[c]
}

/^node: \{ title: / {
	t = $0
	sub(/^node: \{ title: "/, "", t)
	title = t
	sub(/".*/, "", title)
	lab = t
	sub(/^[^"]*" label: "/, "", lab)
	sub(/".*/, "", lab)
	nm = name_of(lab)
	tname[title] = nm
	if (match(lab, /[0-9]+ bytes/)) {
		s = substr(lab, RSTART, RLENGTH)
		sub(/ bytes/, "", s)
		if (!(nm in size) || s + 0 > size[nm])
			size[nm] = s + 0
	}
	next
}

/^edge: \{ sourcename: / {
	t = $0
	sub(/^edge: \{ sourcename: "/, "", t)
	src = t
	sub(/".*/, "", src)
	dst = t
	sub(/^[^"]*" targetname: "/, "", dst)
	sub(/".*/, "", dst)
	esrc[++ne] = src
	edst[ne] = dst
	next
}

END {
	for (i = 1; i <= ne; i++) {
		a = (esrc[i] in tname) ? tname[esrc[i]] : esrc[i]
		b = (edst[i] in tname) ? tname[edst[i]] : edst[i]
		if (!((a SUBSEP b) in adj)) {
			adj[a SUBSEP b] = 1
			adjl[a] = adjl[a] " " b
		}
		fn[a] = 1
	}
	for (f in fn)
		if (!(f in idx))
			scc(f)
	worst = 0
	for (f in fn) {
		if (!(f in size))
			continue
		d = depth(comp[f])
		dd[f] = d
		if (d > worst)
			worst = d
	}
	# Print the deepest few chains (top, default 1).
	if (top == "")
		top = 1
	shown = 0
	while (shown < top) {
		bf = ""
		bd = -1
		for (f in dd)
			if (!(f in done) && (dd[f] > bd ||
			    (dd[f] == bd && f < bf))) {
				bd = dd[f]
				bf = f
			}
		if (bf == "")
			break
		done[bf] = 1
		line = bd ":"
		x = bf
		n = 0
		while (x != "" && n < 40) {
			if (ncm[comp[x]] > 1) {
				# A cycle: its members, each counted once.
				line = line " [" substr(cmem[comp[x]], 2) "](" csize[comp[x]] ")"
			} else
				line = line " " x "(" (x in size ? size[x] : 0) ")"
			x = cnext[comp[x]]
			if (x != "")
				line = line " >"
			n++
		}
		print line
		shown++
	}
	if (limit != "" && worst > limit + 0) {
		printf("stackdepth: %d bytes is more than the limit of %d\n",
		    worst, limit) > "/dev/stderr"
		exit 1
	}
	exit 0
}
