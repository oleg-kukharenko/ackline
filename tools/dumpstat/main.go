// SPDX-License-Identifier: Apache-2.0
// dumpstat: statistics of a J1939 bus recording in `candump -L` format
// (docs/test-bench.md). Writes a Markdown report.
//
//	go run . -in bus.log -out report.md [-bitrate 250000] [-point "..."]
//
// The VIN is never printed: a VIN found in the recording is reported as
// "VIN present, length N".
package main

import (
	"bufio"
	"crypto/sha256"
	"encoding/hex"
	"flag"
	"fmt"
	"io"
	"math"
	"os"
	"sort"
	"strconv"
	"strings"
)

type frame struct {
	t    float64 // s
	id   uint32
	ext  bool
	data []byte
}

func pgnOf(id uint32) uint32 {
	dp := (id >> 24) & 3
	pf := (id >> 16) & 0xFF
	ps := (id >> 8) & 0xFF
	if pf < 240 {
		return dp<<16 | pf<<8
	}
	return dp<<16 | pf<<8 | ps
}

func daOf(id uint32) uint8 {
	if (id>>16)&0xFF < 240 {
		return uint8(id >> 8)
	}
	return 0xFF
}

func saOf(id uint32) uint8 { return uint8(id) }

// parse reads lines "(1700000000.123456) iface ID#DATA".
func parse(r io.Reader) ([]frame, int) {
	var out []frame
	bad := 0
	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		f := strings.Fields(sc.Text())
		if len(f) < 3 || !strings.HasPrefix(f[0], "(") {
			bad++
			continue
		}
		t, err := strconv.ParseFloat(strings.Trim(f[0], "()"), 64)
		if err != nil {
			bad++
			continue
		}
		idHex, dataHex, ok := strings.Cut(f[2], "#")
		if !ok || strings.HasPrefix(dataHex, "#") || strings.HasPrefix(dataHex, "R") {
			bad++ // CAN FD or remote frames are not J1939 data
			continue
		}
		id, err := strconv.ParseUint(idHex, 16, 32)
		if err != nil {
			bad++
			continue
		}
		data, err := hex.DecodeString(dataHex)
		if err != nil || len(data) > 8 {
			bad++
			continue
		}
		out = append(out, frame{t: t, id: uint32(id), ext: len(idHex) == 8, data: data})
	}
	return out, bad
}

type stream struct {
	pgn     uint32
	sa      uint8
	n       int
	answers int // frames that answered a request
	first   float64
	last    float64
	minP    float64
	maxP    float64
	dlcs    map[int]int
}

type tpSession struct {
	kind    string // BAM or RTS/CTS
	sa, da  uint8
	pgn     uint32
	size    int
	packets int
	got     int
	lastT   float64
	maxGap  float64
	broken  bool
	payload []byte
}

var wanted = []struct {
	pgn  uint32
	name string
}{
	{61444, "EEC1 engine speed"},
	{65265, "CCVS wheel-based speed"},
	{65217, "VDHR high-resolution distance"},
	{65248, "VD distance"},
	{65253, "HOURS engine hours"},
	{65260, "VI vehicle identification"},
	{65226, "DM1 active faults"},
}

func pgn24(b []byte) uint32 { return uint32(b[0]) | uint32(b[1])<<8 | uint32(b[2])<<16 }

func le32(b []byte) (uint32, bool) {
	if len(b) < 4 {
		return 0, false
	}
	v := uint32(b[0]) | uint32(b[1])<<8 | uint32(b[2])<<16 | uint32(b[3])<<24
	return v, v < 0xFAFFFFFF
}

func value(pgn uint32, d []byte) string {
	switch pgn {
	case 65253:
		if v, ok := le32(d); ok {
			return fmt.Sprintf("%.2f h", float64(v)*0.05)
		}
	case 65248:
		if len(d) >= 8 {
			if v, ok := le32(d[4:8]); ok {
				return fmt.Sprintf("%.3f km", float64(v)*0.125)
			}
		}
	case 65217:
		if v, ok := le32(d); ok {
			return fmt.Sprintf("%.3f km", float64(v)*5/1000)
		}
	}
	return "n/a"
}

func main() {
	in := flag.String("in", "", "recording in candump -L format")
	out := flag.String("out", "", "Markdown report (default stdout)")
	bitrate := flag.Int("bitrate", 0, "bus bitrate the recording was taken at (reported only)")
	point := flag.String("point", "", "connection point (reported only)")
	flag.Parse()
	if *in == "" {
		flag.Usage()
		os.Exit(2)
	}
	raw, err := os.ReadFile(*in)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	sum := sha256.Sum256(raw)
	frames, bad := parse(strings.NewReader(string(raw)))
	if len(frames) == 0 {
		fmt.Fprintln(os.Stderr, "no frames parsed")
		os.Exit(1)
	}
	sort.SliceStable(frames, func(i, j int) bool { return frames[i].t < frames[j].t })

	// Separate answers to requests from what the vehicle sends by itself: a
	// frame (or transport announcement) of a PGN within 1.25 s after a
	// request for that PGN is an answer.
	isAnswer := make([]bool, len(frames))
	tpSpont := map[uint32]int{}
	tpAns := map[uint32]int{}
	lastReq := map[uint32]float64{}
	for i, f := range frames {
		if !f.ext {
			continue
		}
		pg := pgnOf(f.id)
		switch {
		case pg == 59904 && len(f.data) >= 3:
			lastReq[pgn24(f.data)] = f.t
			continue
		case pg == 60416 && len(f.data) == 8 && (f.data[0] == 0x20 || f.data[0] == 0x10):
			tp := pgn24(f.data[5:])
			if t, ok := lastReq[tp]; ok && f.t-t <= 1.25 {
				tpAns[tp]++
				delete(lastReq, tp)
			} else {
				tpSpont[tp]++
			}
			continue
		}
		if t, ok := lastReq[pg]; ok && f.t-t <= 1.25 {
			isAnswer[i] = true
			delete(lastReq, pg)
		}
	}

	w := os.Stdout
	if *out != "" {
		f, err := os.Create(*out)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		defer f.Close()
		w = f
	}
	p := func(format string, a ...any) { fmt.Fprintf(w, format, a...) }

	// ---- general ----
	dur := frames[len(frames)-1].t - frames[0].t
	ext := 0
	perSec := map[int64]int{}
	sources := map[uint8]int{}
	for _, f := range frames {
		if f.ext {
			ext++
			sources[saOf(f.id)]++
		}
		perSec[int64(math.Floor(f.t))]++
	}
	peak := 0
	for _, n := range perSec {
		if n > peak {
			peak = n
		}
	}
	p("# Bus recording statistics\n\n")
	p("| | |\n| --- | --- |\n")
	p("| File SHA-256 | `%x` |\n", sum)
	if *bitrate > 0 {
		p("| Bitrate | %d bit/s (stated) |\n", *bitrate)
	}
	if *point != "" {
		p("| Connection point | %s (stated) |\n", *point)
	}
	p("| Duration | %.1f s |\n| Frames | %d (unparsed lines: %d) |\n", dur, len(frames), bad)
	p("| Mean rate | %.1f frames/s |\n| Peak rate | %d frames in one second |\n", float64(len(frames))/math.Max(dur, 1e-9), peak)
	p("| 29-bit identifiers | %.1f %% |\n\n", 100*float64(ext)/float64(len(frames)))

	// ---- streams per (PGN, SA) ----
	streams := map[[2]uint32]*stream{}
	firstVal := map[uint32]string{}
	lastVal := map[uint32]string{}
	for i, f := range frames {
		if !f.ext {
			continue
		}
		pg := pgnOf(f.id)
		k := [2]uint32{pg, uint32(saOf(f.id))}
		s := streams[k]
		if s == nil {
			s = &stream{pgn: pg, sa: saOf(f.id), first: f.t, minP: math.Inf(1), dlcs: map[int]int{}}
			streams[k] = s
		} else {
			d := f.t - s.last
			s.minP = math.Min(s.minP, d)
			s.maxP = math.Max(s.maxP, d)
		}
		s.n++
		if isAnswer[i] {
			s.answers++
		}
		s.last = f.t
		s.dlcs[len(f.data)]++
		if pg == 65253 || pg == 65248 || pg == 65217 {
			if v := value(pg, f.data); v != "n/a" {
				if _, ok := firstVal[pg]; !ok {
					firstVal[pg] = v
				}
				lastVal[pg] = v
			}
		}
	}
	keys := make([][2]uint32, 0, len(streams))
	for k := range streams {
		keys = append(keys, k)
	}
	sort.Slice(keys, func(i, j int) bool {
		if keys[i][0] != keys[j][0] {
			return keys[i][0] < keys[j][0]
		}
		return keys[i][1] < keys[j][1]
	})
	period := func(s *stream) (mean, min, max string) {
		if s.n < 2 {
			return "—", "—", "—"
		}
		return fmt.Sprintf("%.1f", 1000*(s.last-s.first)/float64(s.n-1)), fmt.Sprintf("%.1f", 1000*s.minP), fmt.Sprintf("%.1f", 1000*s.maxP)
	}

	// ---- the PGNs an ELD needs ----
	p("## PGNs needed by the ELD\n\n")
	p("\"By itself\" counts frames and transport sessions that did not answer a request (an answer is the PGN within 1.25 s after a request for it).\n\n")
	p("| PGN | Message | By itself | Frames by itself | Answers to requests | Transport sessions by itself / as answer | Source(s) | Mean period, ms | First value | Last value |\n| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |\n")
	for _, wn := range wanted {
		var srcs []string
		var per string
		spont, answers := 0, 0
		for _, k := range keys {
			if k[0] == wn.pgn {
				s := streams[k]
				m, _, _ := period(s)
				srcs = append(srcs, fmt.Sprintf("0x%02X", s.sa))
				per = m
				spont += s.n - s.answers
				answers += s.answers
			}
		}
		present := "no"
		if spont > 0 || tpSpont[wn.pgn] > 0 {
			present = "yes"
		}
		tpCol := fmt.Sprintf("%d / %d", tpSpont[wn.pgn], tpAns[wn.pgn])
		fv, lv := firstVal[wn.pgn], lastVal[wn.pgn]
		if wn.pgn != 65253 && wn.pgn != 65248 && wn.pgn != 65217 {
			fv, lv = "", ""
		}
		p("| %d | %s | %s | %d | %d | %s | %s | %s | %s | %s |\n", wn.pgn, wn.name, present, spont, answers, tpCol, strings.Join(srcs, ", "), per, fv, lv)
	}
	p("\n(VIN, if any, is reported under transport sessions without its text.)\n\n")

	p("## Messages by PGN and source\n\n| PGN | Hex | SA | Frames | Mean period, ms | Min, ms | Max, ms | DLC |\n| --- | --- | --- | --- | --- | --- | --- | --- |\n")
	for _, k := range keys {
		s := streams[k]
		m, mn, mx := period(s)
		var dl []string
		for d, n := range s.dlcs {
			dl = append(dl, fmt.Sprintf("%d×%d", d, n))
		}
		sort.Strings(dl)
		p("| %d | %05X | 0x%02X | %d | %s | %s | %s | %s |\n", s.pgn, s.pgn, s.sa, s.n, m, mn, mx, strings.Join(dl, " "))
	}

	// ---- requests 59904 ----
	type reqKey struct {
		sa, da uint8
		pgn    uint32
	}
	reqs := map[reqKey][2]int{} // count, answered
	for i, f := range frames {
		if !f.ext || pgnOf(f.id) != 59904 || len(f.data) < 3 {
			continue
		}
		want := uint32(f.data[0]) | uint32(f.data[1])<<8 | uint32(f.data[2])<<16
		k := reqKey{saOf(f.id), daOf(f.id), want}
		c := reqs[k]
		c[0]++
		for _, g := range frames[i+1:] {
			if g.t-f.t > 1.25 {
				break
			}
			if !g.ext {
				continue
			}
			gp := pgnOf(g.id)
			fromTarget := k.da == 0xFF || saOf(g.id) == k.da
			if !fromTarget {
				continue
			}
			if gp == want || (gp == 59392 && len(g.data) == 8 && uint32(g.data[5])|uint32(g.data[6])<<8|uint32(g.data[7])<<16 == want) ||
				(gp == 60416 && len(g.data) == 8 && (g.data[0] == 0x20 || g.data[0] == 0x10) && uint32(g.data[5])|uint32(g.data[6])<<8|uint32(g.data[7])<<16 == want) {
				c[1]++
				break
			}
		}
		reqs[k] = c
	}
	p("\n## Requests (PGN 59904)\n\n")
	if len(reqs) == 0 {
		p("None in the recording.\n")
	} else {
		p("| From | To | Requested PGN | Count | Answered within 1.25 s |\n| --- | --- | --- | --- | --- |\n")
		for k, c := range reqs {
			p("| 0x%02X | 0x%02X | %d | %d | %d |\n", k.sa, k.da, k.pgn, c[0], c[1])
		}
	}

	// ---- transport sessions ----
	open := map[[2]uint8]*tpSession{}
	var done []*tpSession
	closeS := func(k [2]uint8, broken bool) {
		if s := open[k]; s != nil {
			s.broken = broken || s.got < s.packets
			done = append(done, s)
			delete(open, k)
		}
	}
	for _, f := range frames {
		if !f.ext || len(f.data) < 8 {
			continue
		}
		pg := pgnOf(f.id)
		k := [2]uint8{saOf(f.id), daOf(f.id)}
		switch pg {
		case 60416:
			ctl := f.data[0]
			tpg := uint32(f.data[5]) | uint32(f.data[6])<<8 | uint32(f.data[7])<<16
			switch ctl {
			case 0x20, 0x10:
				closeS(k, true)
				kind := "BAM"
				if ctl == 0x10 {
					kind = "RTS/CTS"
				}
				open[k] = &tpSession{kind: kind, sa: k[0], da: k[1], pgn: tpg, size: int(f.data[1]) | int(f.data[2])<<8, packets: int(f.data[3]), lastT: f.t}
			case 0xFF:
				closeS(k, true)
				closeS([2]uint8{k[1], k[0]}, true)
			}
		case 60160:
			s := open[k]
			if s == nil {
				continue
			}
			g := f.t - s.lastT
			if g > s.maxGap {
				s.maxGap = g
			}
			if int(f.data[0]) != s.got+1 || g > 0.75 { // T1
				s.broken = true
			}
			s.lastT = f.t
			s.got++
			s.payload = append(s.payload, f.data[1:]...)
			if s.got >= s.packets {
				closeS(k, s.broken)
			}
		}
	}
	for k := range open {
		closeS(k, true)
	}
	type tpAgg struct {
		n, broken int
		sizes     map[int]bool
		maxGap    float64
		vinLen    int
	}
	agg := map[string]*tpAgg{}
	for _, s := range done {
		key := fmt.Sprintf("%s|%d|0x%02X", s.kind, s.pgn, s.sa)
		a := agg[key]
		if a == nil {
			a = &tpAgg{sizes: map[int]bool{}}
			agg[key] = a
		}
		a.n++
		if s.broken {
			a.broken++
		}
		a.sizes[s.size] = true
		a.maxGap = math.Max(a.maxGap, s.maxGap)
		if s.pgn == 65260 && !s.broken {
			n := s.size
			if i := strings.IndexByte(string(s.payload), '*'); i >= 0 && i < n {
				n = i
			}
			a.vinLen = n
		}
	}
	p("\n## Transport sessions\n\n")
	if len(agg) == 0 {
		p("None in the recording.\n")
	} else {
		p("| Kind | PGN | Source | Sessions | Broken | Sizes, bytes | Max gap between packets, ms | Note |\n| --- | --- | --- | --- | --- | --- | --- | --- |\n")
		ak := make([]string, 0, len(agg))
		for k := range agg {
			ak = append(ak, k)
		}
		sort.Strings(ak)
		for _, k := range ak {
			a := agg[k]
			parts := strings.Split(k, "|")
			var sz []string
			for s := range a.sizes {
				sz = append(sz, strconv.Itoa(s))
			}
			sort.Strings(sz)
			note := ""
			if a.vinLen > 0 {
				note = fmt.Sprintf("VIN present, length %d", a.vinLen)
			}
			p("| %s | %s | %s | %d | %d | %s | %.1f | %s |\n", parts[0], parts[1], parts[2], a.n, a.broken, strings.Join(sz, ", "), 1000*a.maxGap, note)
		}
	}

	// ---- sources ----
	p("\n## Source addresses\n\n| SA | Frames |\n| --- | --- |\n")
	sk := make([]int, 0, len(sources))
	for s := range sources {
		sk = append(sk, int(s))
	}
	sort.Ints(sk)
	for _, s := range sk {
		p("| 0x%02X | %d |\n", s, sources[uint8(s)])
	}
}
