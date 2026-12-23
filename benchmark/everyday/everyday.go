package main

import (
	"container/heap"
	"fmt"
	"sort"
	"strconv"
	"strings"
	"time"
)

func rnd(s int) int { return (s*1103515245 + 12345) & 0x7fffffff }

var WORDS = strings.Split("the quick brown fox jumps over lazy dog and runs away from big bad wolf near river bank while sun sets behind tall green hills", " ")

func makeText(n int) string {
	var b strings.Builder
	s := 42
	for i := 0; i < n; i++ {
		s = rnd(s)
		b.WriteString(WORDS[(s>>8)%len(WORDS)])
		if i%12 == 11 {
			b.WriteString("\n")
		} else {
			b.WriteString(" ")
		}
	}
	return b.String()
}
func makeCsv(n int) string {
	var b strings.Builder
	s := 7
	for i := 0; i < n; i++ {
		s = rnd(s)
		fmt.Fprintf(&b, "%d,name%d,%d,%d\n", i, s%1000, s%97, (s>>5)%10000)
	}
	return b.String()
}

var TEXT = makeText(200000)
var CSV = makeCsv(100000)

func row(name string, f func() int) {
	best := int64(1) << 60
	r := 0
	for i := 0; i < 5; i++ {
		t := time.Now()
		r = f()
		d := time.Since(t).Nanoseconds()
		if d < best {
			best = d
		}
	}
	fmt.Println(name, r, best/1000)
}
func charLoop() int {
	n := 0
	for i := 0; i < len(TEXT); i++ {
		c := TEXT[i]
		if c == 'e' || c == 'o' {
			n++
		}
	}
	return n
}
func charIndex() int {
	words, i := 0, 0
	t := TEXT
	for i < len(t) {
		for i < len(t) && (t[i] == ' ' || t[i] == '\n') {
			i++
		}
		st := i
		for i < len(t) && t[i] != ' ' && t[i] != '\n' {
			i++
		}
		if i > st {
			words++
		}
	}
	return words
}
func isDig() int {
	n := 0
	for i := 0; i < len(CSV); i++ {
		if CSV[i] >= '0' && CSV[i] <= '9' {
			n++
		}
	}
	return n
}

type Person struct {
	name string
	age  int
}

func people(n int) []*Person {
	out := []*Person{}
	s := 1
	for i := 0; i < n; i++ {
		s = rnd(s)
		out = append(out, &Person{"n" + strconv.Itoa(s%100000), (s >> 4) % 100000})
	}
	return out
}
func matmul(n int) int {
	a, b, c := [][]float64{}, [][]float64{}, [][]float64{}
	for i := 0; i < n; i++ {
		x, y := []float64{}, []float64{}
		for j := 0; j < n; j++ {
			x = append(x, float64(i*j%7))
			y = append(y, float64(i+j))
		}
		a = append(a, x)
		b = append(b, y)
		c = append(c, make([]float64, n))
	}
	for i := 0; i < n; i++ {
		for j := 0; j < n; j++ {
			s := 0.0
			for k := 0; k < n; k++ {
				s += a[i][k] * b[k][j]
			}
			c[i][j] = s
		}
	}
	return int(c[n-1][n-2])
}
func sieve(n int) int {
	p := make([]bool, n+1)
	for i := range p {
		p[i] = true
	}
	for i := 2; i*i <= n; i++ {
		if p[i] {
			for j := i * i; j <= n; j += i {
				p[j] = false
			}
		}
	}
	c := 0
	for k := 2; k <= n; k++ {
		if p[k] {
			c++
		}
	}
	return c
}
func edit(a, b string) int {
	dp := [][]int{}
	for i := 0; i <= len(a); i++ {
		dp = append(dp, make([]int, len(b)+1))
		dp[i][0] = i
	}
	for j := 0; j <= len(b); j++ {
		dp[0][j] = j
	}
	for i := 1; i <= len(a); i++ {
		for j := 1; j <= len(b); j++ {
			cost := 1
			if a[i-1] == b[j-1] {
				cost = 0
			}
			m := dp[i-1][j] + 1
			if dp[i][j-1]+1 < m {
				m = dp[i][j-1] + 1
			}
			if dp[i-1][j-1]+cost < m {
				m = dp[i-1][j-1] + cost
			}
			dp[i][j] = m
		}
	}
	return dp[len(a)][len(b)]
}

type P struct{ x, y int }

func bfs(n int) int {
	seen := map[P]struct{}{}
	q := []P{{0, 0}}
	seen[P{0, 0}] = struct{}{}
	c := 0
	for len(q) > 0 {
		p := q[0]
		q = q[1:]
		c++
		for _, d := range []P{{1, 0}, {0, 1}, {-1, 0}, {0, -1}} {
			x, y := p.x+d.x, p.y+d.y
			if x < 0 || y < 0 || x >= n || y >= n || (x*7+y*13)%5 == 0 {
				continue
			}
			if _, ok := seen[P{x, y}]; !ok {
				seen[P{x, y}] = struct{}{}
				q = append(q, P{x, y})
			}
		}
	}
	return c
}

type H []int

func (h H) Len() int           { return len(h) }
func (h H) Less(i, j int) bool { return h[i] < h[j] }
func (h H) Swap(i, j int)      { h[i], h[j] = h[j], h[i] }
func (h *H) Push(x any)        { *h = append(*h, x.(int)) }
func (h *H) Pop() any          { o := *h; x := o[len(o)-1]; *h = o[:len(o)-1]; return x }
func heapT(n int) int {
	h := &H{}
	s := 3
	for i := 0; i < n; i++ {
		s = rnd(s)
		heap.Push(h, s)
	}
	t := 0
	for i := 0; i < n; i++ {
		t = (t*31 + heap.Pop(h).(int)) & 0xffffffff
	}
	return t
}

type Expr struct {
	k, n int
	xs   []*Expr
}

func build(d int) *Expr {
	if d == 0 {
		return &Expr{0, 3, nil}
	}
	if d%2 == 0 {
		return &Expr{1, 0, []*Expr{build(d - 1), build(d - 1)}}
	}
	return &Expr{2, 0, []*Expr{build(d - 1), build(d - 1)}}
}
func eval(e *Expr) int {
	switch e.k {
	case 0:
		return e.n
	case 1:
		return (eval(e.xs[0]) + eval(e.xs[1])) % 1000003
	}
	return eval(e.xs[0]) * eval(e.xs[1]) % 1000003
}

type Shape interface{ area() float64 }
type Sq struct{ s float64 }
type Ci struct{ r float64 }

func (s *Sq) area() float64 { return s.s * s.s }
func (s *Ci) area() float64 { return s.r * s.r * 3 }

type Node struct {
	key  int
	l, r *Node
}

func bst(n int) int {
	root := &Node{key: 1 << 30}
	s, c := 9, 0
	for i := 0; i < n; i++ {
		s = rnd(s)
		cur := root
		for {
			if s < cur.key {
				if cur.l == nil {
					cur.l = &Node{key: s}
					c++
					break
				}
				cur = cur.l
			} else if s > cur.key {
				if cur.r == nil {
					cur.r = &Node{key: s}
					c++
					break
				}
				cur = cur.r
			} else {
				break
			}
		}
	}
	return c
}
func lines(s string) []string {
	l := strings.Split(s, "\n")
	if l[len(l)-1] == "" {
		l = l[:len(l)-1]
	}
	return l
}
func main() {
	row("char_loop", charLoop)
	row("char_index", charIndex)
	row("char_isdigit", isDig)
	pad := []string{}
	for i := 0; i < 200000; i++ {
		pad = append(pad, fmt.Sprintf("   item %d  ", i))
	}
	row("trim", func() int {
		n := 0
		for _, x := range pad {
			n += len(strings.TrimSpace(x))
		}
		return n
	})
	row("upper", func() int {
		n := 0
		for _, x := range pad {
			n += int(strings.ToUpper(x)[0])
		}
		return n
	})
	ls := lines(TEXT)
	row("replace_lines", func() int {
		n := 0
		for _, x := range ls {
			n += len(strings.ReplaceAll(x, "the", "THAT"))
		}
		return n
	})
	row("replace_text", func() int { return len(strings.ReplaceAll(TEXT, "the", "THAT")) })
	row("grep_lines", func() int {
		n := 0
		for _, l := range ls {
			if strings.HasPrefix(l, "the") || strings.Contains(l, "wolf near") || strings.HasSuffix(l, "hills") {
				n++
			}
		}
		return n
	})
	row("csv_sum", func() int {
		t := 0
		for _, l := range lines(CSV) {
			f := strings.Split(l, ",")
			a, _ := strconv.Atoi(f[2])
			b, _ := strconv.Atoi(f[3])
			t += a * b
		}
		return t
	})
	row("word_freq", func() int {
		c := map[string]int{}
		for _, l := range lines(TEXT) {
			for _, w := range strings.Split(l, " ") {
				c[w] = c[w] + 1
			}
		}
		v := []int{}
		for _, x := range c {
			v = append(v, x)
		}
		sort.Slice(v, func(i, j int) bool { return v[i] > v[j] })
		return v[0]
	})
	ps := people(200000)
	row("sort_by_int", func() int {
		q := append([]*Person{}, ps...)
		sort.SliceStable(q, func(i, j int) bool { return q[i].age < q[j].age })
		return q[0].age + q[1000].age
	})
	row("sort_by_str", func() int {
		q := append([]*Person{}, ps...)
		sort.SliceStable(q, func(i, j int) bool { return q[i].name < q[j].name })
		return len(q[1000].name)
	})
	row("matmul", func() int { return matmul(300) })
	row("sieve", func() int { return sieve(5000000) })
	ea, eb := TEXT[0:2000], TEXT[3000:5000]
	row("edit_distance", func() int { return edit(ea, eb) })
	row("grid_bfs", func() int { return bfs(300) })
	row("heap", func() int { return heapT(200000) })
	tr := build(18)
	row("enum_eval", func() int { return eval(tr) })
	row("enum_build", func() int { return eval(build(16)) })
	sh := []Shape{}
	for i := 0; i < 100000; i++ {
		if i%3 == 0 {
			sh = append(sh, &Sq{float64(i)})
		} else {
			sh = append(sh, &Ci{float64(i)})
		}
	}
	row("trait_calls", func() int {
		t := 0.0
		for k := 0; k < 20; k++ {
			for _, s := range sh {
				t += s.area()
			}
		}
		return int(t / 1000000)
	})
	row("build_text", func() int {
		n := 300000
		var b strings.Builder
		for i := 0; i < n; i++ {
			b.WriteString("item ")
			b.WriteString(strconv.Itoa(i))
			b.WriteString(": ")
			b.WriteString(strconv.Itoa(i * 7))
			b.WriteString(" of ")
			b.WriteString(strconv.Itoa(n))
			b.WriteString("\n")
		}
		return len(b.String())
	})
	row("build_join", func() int {
		p := []string{}
		for i := 0; i < 300000; i++ {
			p = append(p, "k"+strconv.Itoa(i)+"="+strconv.Itoa(i%10))
		}
		return len(strings.Join(p, "&"))
	})
	row("reverse_str", func() int {
		b := []byte{}
		for i := len(TEXT) - 1; i >= 0; i-- {
			b = append(b, TEXT[i])
		}
		s := string(b)
		return len(s) + int(s[0])
	})
	row("bst", func() int { return bst(200000) })
	row("tasks", func() int {
		n := 100000
		cs := []chan int{}
		for i := 0; i < n; i++ {
			c := make(chan int, 1)
			cs = append(cs, c)
			go func() { c <- i * 2 }()
		}
		t := 0
		for _, c := range cs {
			t += <-c
		}
		return t
	})
	row("collatz", func() int {
		b, a := 0, 0
		for i := 1; i < 300000; i++ {
			x, c := i, 0
			for x != 1 {
				if x%2 == 0 {
					x = x / 2
				} else {
					x = 3*x + 1
				}
				c++
			}
			if c > b {
				b = c
				a = i
			}
		}
		return a
	})
	row("int_dict", func() int {
		d := map[int]int{}
		s := 5
		for i := 0; i < 1000000; i++ {
			s = rnd(s)
			k := s % 5000
			d[k] = d[k] + 1
		}
		t := 0
		for k := range d {
			t += k * d[k]
		}
		return t
	})
	nums := []int{}
	for i := 0; i < 1000000; i++ {
		nums = append(nums, i)
	}
	row("hof", func() int {
		a := []int{}
		for _, x := range nums {
			a = append(a, x*3)
		}
		b := []int{}
		for _, x := range a {
			if x%2 == 0 {
				b = append(b, x)
			}
		}
		t := 0
		for _, x := range b {
			t += x
		}
		return t
	})
	row("set_ops", func() int {
		n := 200000
		a, b := map[int]bool{}, map[int]bool{}
		for i := 0; i < n; i++ {
			a[i*3] = true
			b[i*5] = true
		}
		in, un := map[int]bool{}, map[int]bool{}
		for k := range a {
			un[k] = true
			if b[k] {
				in[k] = true
			}
		}
		for k := range b {
			un[k] = true
		}
		return len(in) + len(un)
	})
	row("float_text", func() int {
		t := 0
		for i := 0; i < 200000; i++ {
			t += len(strconv.FormatFloat(float64(i)/7, 'g', -1, 64))
		}
		return t
	})
}
