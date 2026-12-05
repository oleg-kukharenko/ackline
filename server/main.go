// SPDX-License-Identifier: Apache-2.0

// ackline-server receives journal records relayed by the phone and stores them
// per device, in the same 24-byte record format as the device's journal, so a
// stored journal can be compared with the device's byte for byte.
//
// A batch is acknowledged (HTTP 200) only after it is on disk (fsync). Records
// the server already holds are accepted again without being stored twice, so
// the phone may resend a batch whose answer it never saw. A batch that would
// leave a gap is refused with 409 and the number the server expects next.
package main

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"html/template"
	"io"
	"log"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
)

const (
	recordSize   = 24
	maxBatchSize = 4096 * recordSize // 98,304 bytes
)

var deviceID = regexp.MustCompile(`^[A-Za-z0-9_-]{1,64}$`)

// crc16 is CRC-16/CCITT-FALSE: polynomial 0x1021, init 0xFFFF, no reflection.
func crc16(b []byte) uint16 {
	crc := uint16(0xFFFF)
	for _, x := range b {
		crc ^= uint16(x) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = crc<<1 ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

func recordSeq(r []byte) uint32 { return binary.LittleEndian.Uint32(r[0:4]) }

func recordValid(r []byte) bool {
	return crc16(r[:22]) == binary.LittleEndian.Uint16(r[22:24])
}

// device is one stored journal: record N at offset (N-1)*24.
type device struct {
	mu       sync.Mutex
	id       string
	f        *os.File
	last     uint32
	updated  time.Time
	received uint64 // records stored since the server started
	resent   uint64 // records received again and recognised as duplicates
}

type store struct {
	dir     string
	mu      sync.Mutex
	devices map[string]*device
}

func openStore(dir string) (*store, error) {
	if err := os.MkdirAll(dir, 0o750); err != nil {
		return nil, err
	}
	s := &store{dir: dir, devices: map[string]*device{}}
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil, err
	}
	for _, e := range entries {
		if e.IsDir() && deviceID.MatchString(e.Name()) {
			if _, err := s.device(e.Name()); err != nil {
				return nil, err
			}
		}
	}
	return s, nil
}

// device opens (or creates) a device's journal. A torn tail left by a crash in
// the middle of a write is cut back to whole, valid, consecutive records.
func (s *store) device(id string) (*device, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if d, ok := s.devices[id]; ok {
		return d, nil
	}
	if err := os.MkdirAll(filepath.Join(s.dir, id), 0o750); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(filepath.Join(s.dir, id, "journal.bin"), os.O_RDWR|os.O_CREATE, 0o640)
	if err != nil {
		return nil, err
	}
	data, err := io.ReadAll(f)
	if err != nil {
		f.Close()
		return nil, err
	}
	var last uint32
	for off := 0; off+recordSize <= len(data); off += recordSize {
		r := data[off : off+recordSize]
		if !recordValid(r) || recordSeq(r) != last+1 {
			break
		}
		last++
	}
	if int64(len(data)) != int64(last)*recordSize {
		log.Printf("device %s: cutting journal from %d to %d bytes", id, len(data), int64(last)*recordSize)
		if err := f.Truncate(int64(last) * recordSize); err != nil {
			f.Close()
			return nil, err
		}
	}
	st, _ := f.Stat()
	d := &device{id: id, f: f, last: last, updated: st.ModTime()}
	s.devices[id] = d
	return d, nil
}

type appendError struct {
	status int
	code   string
	next   uint32
	seq    uint32
}

func (e *appendError) Error() string { return e.code }

// add stores a batch of consecutive records. Records the device already holds
// must be byte-identical to the stored ones; new ones must follow without a gap.
func (d *device) add(batch []byte) (stored, dup int, err error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	n := len(batch) / recordSize
	first := recordSeq(batch)
	for i := 0; i < n; i++ {
		r := batch[i*recordSize : (i+1)*recordSize]
		if !recordValid(r) {
			return 0, 0, &appendError{status: 400, code: "bad_crc", seq: recordSeq(r)}
		}
		if recordSeq(r) != first+uint32(i) {
			return 0, 0, &appendError{status: 400, code: "not_consecutive", seq: recordSeq(r)}
		}
	}
	if first == 0 {
		return 0, 0, &appendError{status: 400, code: "seq_zero"}
	}
	if first > d.last+1 {
		return 0, 0, &appendError{status: 409, code: "gap", next: d.last + 1}
	}
	// Overlap with what is already stored: must be identical.
	for i := 0; i < n; i++ {
		seq := first + uint32(i)
		if seq > d.last {
			break
		}
		have := make([]byte, recordSize)
		if _, err := d.f.ReadAt(have, int64(seq-1)*recordSize); err != nil {
			return 0, 0, err
		}
		if string(have) != string(batch[i*recordSize:(i+1)*recordSize]) {
			return 0, 0, &appendError{status: 409, code: "conflict", seq: seq, next: d.last + 1}
		}
		dup++
	}
	fresh := batch[dup*recordSize:]
	if len(fresh) > 0 {
		if _, err := d.f.WriteAt(fresh, int64(d.last)*recordSize); err != nil {
			return 0, 0, err
		}
		if err := d.f.Sync(); err != nil {
			return 0, 0, err
		}
		d.last += uint32(len(fresh) / recordSize)
		d.updated = time.Now()
	}
	stored = len(fresh) / recordSize
	d.received += uint64(stored)
	d.resent += uint64(dup)
	return stored, dup, nil
}

type server struct {
	st         *store
	tokens     map[string]bool
	adminToken string
	faultMu    sync.Mutex
	faultUntil time.Time
	started    time.Time
}

func bearer(r *http.Request) string {
	h := r.Header.Get("Authorization")
	if strings.HasPrefix(h, "Bearer ") {
		return strings.TrimSpace(h[7:])
	}
	return ""
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(v)
}

func (s *server) faultActive() bool {
	s.faultMu.Lock()
	defer s.faultMu.Unlock()
	return time.Now().Before(s.faultUntil)
}

func (s *server) handleRecords(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	if !s.tokens[bearer(r)] {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "unauthorized"})
		return
	}
	if !deviceID.MatchString(id) {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "bad_device_id"})
		return
	}
	if s.faultActive() {
		writeJSON(w, http.StatusServiceUnavailable, map[string]string{"error": "test_fault"})
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, maxBatchSize+1))
	if err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "read"})
		return
	}
	if len(body) == 0 || len(body) > maxBatchSize || len(body)%recordSize != 0 {
		writeJSON(w, http.StatusBadRequest, map[string]any{"error": "bad_length", "max_bytes": maxBatchSize})
		return
	}
	d, err := s.st.device(id)
	if err != nil {
		log.Printf("device %s: %v", id, err)
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "storage"})
		return
	}
	stored, dup, err := d.add(body)
	var ae *appendError
	switch {
	case errors.As(err, &ae):
		log.Printf("device %s: refused %s (seq %d, next %d)", id, ae.code, ae.seq, ae.next)
		writeJSON(w, ae.status, map[string]any{"error": ae.code, "seq": ae.seq, "next": ae.next})
		return
	case err != nil:
		log.Printf("device %s: %v", id, err)
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "storage"})
		return
	}
	d.mu.Lock()
	last := d.last
	d.mu.Unlock()
	writeJSON(w, http.StatusOK, map[string]any{"last_seq": last, "stored": stored, "duplicates": dup})
}

func (s *server) handleStatus(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	if !s.tokens[bearer(r)] {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "unauthorized"})
		return
	}
	if !deviceID.MatchString(id) {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "bad_device_id"})
		return
	}
	d, err := s.st.device(id)
	if err != nil {
		writeJSON(w, http.StatusInternalServerError, map[string]string{"error": "storage"})
		return
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	writeJSON(w, http.StatusOK, map[string]any{"last_seq": d.last, "updated": d.updated.UTC().Format(time.RFC3339)})
}

// handleFault makes the record endpoint answer 503 for a while, to test the
// phone's retry path: POST /v1/admin/fault?seconds=120 (0 clears it).
func (s *server) handleFault(w http.ResponseWriter, r *http.Request) {
	if s.adminToken == "" || bearer(r) != s.adminToken {
		writeJSON(w, http.StatusUnauthorized, map[string]string{"error": "unauthorized"})
		return
	}
	var sec int
	if _, err := fmt.Sscanf(r.URL.Query().Get("seconds"), "%d", &sec); err != nil || sec < 0 || sec > 3600 {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "seconds 0..3600"})
		return
	}
	s.faultMu.Lock()
	s.faultUntil = time.Now().Add(time.Duration(sec) * time.Second)
	s.faultMu.Unlock()
	log.Printf("test fault: 503 for %d s", sec)
	writeJSON(w, http.StatusOK, map[string]int{"seconds": sec})
}

var page = template.Must(template.New("p").Parse(`<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Ackline server</title>
<meta http-equiv="refresh" content="5">
<style>body{font:16px/1.5 system-ui,sans-serif;margin:24px;color:#1a1817}table{border-collapse:collapse}
td,th{padding:6px 12px;border-bottom:1px solid #ddd;text-align:right}td:first-child,th:first-child{text-align:left}
.f{color:#990f3d}</style></head><body>
<h1>Ackline server</h1><p>Up since {{.Started}}.{{if .Fault}} <b class="f">Test fault active: answering 503.</b>{{end}}</p>
<table><tr><th>Device</th><th>Last record</th><th>Stored since start</th><th>Duplicates</th><th>Last write</th></tr>
{{range .Devices}}<tr><td>{{.ID}}</td><td>{{.Last}}</td><td>{{.Received}}</td><td>{{.Resent}}</td><td>{{.Age}}</td></tr>{{else}}<tr><td colspan="5">No device yet</td></tr>{{end}}
</table></body></html>`))

func (s *server) handlePage(w http.ResponseWriter, r *http.Request) {
	type row struct {
		ID               string
		Last             uint32
		Received, Resent uint64
		Age              string
	}
	var rows []row
	s.st.mu.Lock()
	for _, d := range s.st.devices {
		d.mu.Lock()
		rows = append(rows, row{d.id, d.last, d.received, d.resent, time.Since(d.updated).Round(time.Second).String() + " ago"})
		d.mu.Unlock()
	}
	s.st.mu.Unlock()
	sort.Slice(rows, func(i, j int) bool { return rows[i].ID < rows[j].ID })
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_ = page.Execute(w, map[string]any{"Started": s.started.UTC().Format(time.RFC3339), "Devices": rows, "Fault": s.faultActive()})
}

func (s *server) routes() http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("POST /v1/devices/{id}/records", s.handleRecords)
	mux.HandleFunc("GET /v1/devices/{id}/status", s.handleStatus)
	mux.HandleFunc("POST /v1/admin/fault", s.handleFault)
	mux.HandleFunc("GET /healthz", func(w http.ResponseWriter, r *http.Request) { _, _ = io.WriteString(w, "ok\n") })
	mux.HandleFunc("GET /{$}", s.handlePage)
	return mux
}

func main() {
	listen := flag.String("listen", "127.0.0.1:8795", "address to listen on (behind nginx)")
	dir := flag.String("data", "/var/lib/ackline-server", "directory of the device journals")
	flag.Parse()

	tokens := map[string]bool{}
	for _, t := range strings.Split(os.Getenv("ACKLINE_TOKENS"), ",") {
		if t = strings.TrimSpace(t); t != "" {
			tokens[t] = true
		}
	}
	if len(tokens) == 0 {
		log.Fatal("ACKLINE_TOKENS is empty: set at least one device token")
	}
	st, err := openStore(*dir)
	if err != nil {
		log.Fatal(err)
	}
	s := &server{st: st, tokens: tokens, adminToken: os.Getenv("ACKLINE_ADMIN_TOKEN"), started: time.Now()}
	srv := &http.Server{Addr: *listen, Handler: s.routes(), ReadHeaderTimeout: 10 * time.Second, ReadTimeout: 60 * time.Second}

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stop()
	go func() {
		<-ctx.Done()
		shut, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_ = srv.Shutdown(shut)
	}()
	log.Printf("ackline-server on %s, data in %s, %d device token(s)", *listen, *dir, len(tokens))
	if err := srv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
		log.Fatal(err)
	}
}
