// SPDX-License-Identifier: Apache-2.0
package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// rec builds one record by hand: seq, a fixed timestamp/id/data, CRC.
func rec(seq uint32) []byte {
	b := make([]byte, recordSize)
	binary.LittleEndian.PutUint32(b[0:4], seq)
	copy(b[4:10], []byte{0x10, 0x20, 0x30, 0x40, 0x50, 0x06})
	binary.LittleEndian.PutUint32(b[10:14], 0x0CF00400)
	for i := 14; i < 22; i++ {
		b[i] = byte(seq) + byte(i)
	}
	binary.LittleEndian.PutUint16(b[22:24], crc16(b[:22]))
	return b
}

func recs(from, to uint32) []byte {
	var out []byte
	for s := from; s <= to; s++ {
		out = append(out, rec(s)...)
	}
	return out
}

func newServer(t *testing.T, dir string) *httptest.Server {
	t.Helper()
	st, err := openStore(dir)
	if err != nil {
		t.Fatal(err)
	}
	s := &server{st: st, tokens: map[string]bool{"tok": true}, adminToken: "adm", started: time.Now()}
	ts := httptest.NewServer(s.routes())
	t.Cleanup(ts.Close)
	return ts
}

func post(t *testing.T, ts *httptest.Server, token string, body []byte) (int, map[string]any) {
	t.Helper()
	req, _ := http.NewRequest("POST", ts.URL+"/v1/devices/dev-1/records", bytes.NewReader(body))
	if token != "" {
		req.Header.Set("Authorization", "Bearer "+token)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	var m map[string]any
	_ = json.NewDecoder(resp.Body).Decode(&m)
	return resp.StatusCode, m
}

func TestCRCCheckValue(t *testing.T) {
	if got := crc16([]byte("123456789")); got != 0x29B1 {
		t.Fatalf("crc16 = %#x, want 0x29b1", got)
	}
}

func TestAppendRetryGapConflict(t *testing.T) {
	dir := t.TempDir()
	ts := newServer(t, dir)

	if code, _ := post(t, ts, "", recs(1, 10)); code != 401 {
		t.Fatalf("no token: %d", code)
	}
	if code, m := post(t, ts, "tok", recs(1, 10)); code != 200 || m["last_seq"].(float64) != 10 {
		t.Fatalf("first batch: %d %v", code, m)
	}
	// The phone never saw the answer and resends with more records.
	if code, m := post(t, ts, "tok", recs(5, 20)); code != 200 || m["last_seq"].(float64) != 20 || m["duplicates"].(float64) != 6 {
		t.Fatalf("overlap: %d %v", code, m)
	}
	// A gap is refused with the next expected number.
	if code, m := post(t, ts, "tok", recs(30, 31)); code != 409 || m["next"].(float64) != 21 {
		t.Fatalf("gap: %d %v", code, m)
	}
	// A different record under a stored number is a conflict.
	bad := rec(15)
	bad[14] ^= 1
	binary.LittleEndian.PutUint16(bad[22:24], crc16(bad[:22]))
	if code, _ := post(t, ts, "tok", bad); code != 409 {
		t.Fatalf("conflict: %d", code)
	}
	// A broken CRC is refused before anything is stored.
	broken := recs(21, 22)
	broken[30] ^= 0xFF
	if code, m := post(t, ts, "tok", broken); code != 400 || m["error"] != "bad_crc" {
		t.Fatalf("bad crc: %d %v", code, m)
	}
	data, _ := os.ReadFile(filepath.Join(dir, "dev-1", "journal.bin"))
	if !bytes.Equal(data, recs(1, 20)) {
		t.Fatalf("stored journal differs: %d bytes", len(data))
	}
}

func TestFault503(t *testing.T) {
	ts := newServer(t, t.TempDir())
	req, _ := http.NewRequest("POST", ts.URL+"/v1/admin/fault?seconds=60", nil)
	req.Header.Set("Authorization", "Bearer adm")
	resp, err := http.DefaultClient.Do(req)
	if err != nil || resp.StatusCode != 200 {
		t.Fatalf("set fault: %v %v", err, resp)
	}
	if code, _ := post(t, ts, "tok", recs(1, 2)); code != 503 {
		t.Fatalf("during fault: %d", code)
	}
}

func TestTornTailCutOnOpen(t *testing.T) {
	dir := t.TempDir()
	if err := os.MkdirAll(filepath.Join(dir, "dev-1"), 0o750); err != nil {
		t.Fatal(err)
	}
	torn := append(recs(1, 5), rec(6)[:10]...)
	if err := os.WriteFile(filepath.Join(dir, "dev-1", "journal.bin"), torn, 0o640); err != nil {
		t.Fatal(err)
	}
	ts := newServer(t, dir)
	if code, m := post(t, ts, "tok", recs(6, 8)); code != 200 || m["last_seq"].(float64) != 8 {
		t.Fatalf("after torn tail: %d %v", code, m)
	}
	data, _ := os.ReadFile(filepath.Join(dir, "dev-1", "journal.bin"))
	if !bytes.Equal(data, recs(1, 8)) {
		t.Fatal("journal not repaired")
	}
}
