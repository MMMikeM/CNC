// grblhal-send streams $-settings or a G-code file to grblHAL over USB serial and
// checks every reply.
//
//	go run ./cmd/grblhal-send ../grblhal/settings.txt
//	go run ./cmd/grblhal-send -cmd '$I' -cmd '$pins'
//	go run ./cmd/grblhal-send -cmd '$$'
//	go run ./cmd/grblhal-send -port /dev/cu.usbmodem101 ../grblhal/macros/warmup.nc
//
// Lines are sent one at a time; the tool waits for "ok" or "error:" before the next.
// ';' comments and blank lines are stripped first. Reply lines other than "ok" are
// printed. The exit status is the number of failed lines (errors or timeouts).
package main

import (
	"bufio"
	"bytes"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	"go.bug.st/serial"
)

type multi []string

func (m *multi) String() string     { return strings.Join(*m, ",") }
func (m *multi) Set(s string) error { *m = append(*m, s); return nil }

func main() {
	var cmds multi
	port := flag.String("port", "", "serial device (default: the only /dev/cu.usbmodem* or /dev/ttyACM*)")
	baud := flag.Int("baud", 115200, "baud rate")
	timeout := flag.Duration("timeout", 10*time.Second, "time to wait for ok/error per line")
	flag.Var(&cmds, "cmd", "single command to send (repeatable)")
	flag.Parse()

	commands := []string(cmds)
	for _, file := range flag.Args() {
		lines, err := readCommands(file)
		if err != nil {
			fail(err.Error())
		}
		commands = append(commands, lines...)
	}
	if len(commands) == 0 {
		fail("nothing to send: give a file or -cmd")
	}

	dev := *port
	if dev == "" {
		var err error
		if dev, err = findPort(); err != nil {
			fail(err.Error())
		}
	}

	p, err := serial.Open(dev, &serial.Mode{BaudRate: *baud})
	if err != nil {
		fail(dev + ": " + err.Error())
	}
	defer p.Close()
	p.SetReadTimeout(100 * time.Millisecond)
	s := &session{port: p}

	time.Sleep(500 * time.Millisecond)
	for _, line := range s.drain(300 * time.Millisecond) {
		fmt.Printf("  < %s\n", line)
	}

	failed := 0
	for _, cmd := range commands {
		ok, replies := s.send(cmd, *timeout)
		if ok {
			fmt.Printf("ok  %s\n", cmd)
		} else {
			fmt.Printf("ERR %s\n", cmd)
			failed++
		}
		for _, r := range replies {
			fmt.Printf("      %s\n", r)
		}
		if strings.HasPrefix(strings.ToUpper(cmd), "$RST=") {
			time.Sleep(2 * time.Second)
			for _, line := range s.drain(time.Second) {
				fmt.Printf("  < %s\n", line)
			}
		}
	}

	fmt.Printf("%d sent, %d failed (%s)\n", len(commands), failed, dev)
	if failed > 255 {
		failed = 255
	}
	os.Exit(failed)
}

func fail(msg string) {
	fmt.Fprintln(os.Stderr, "grblhal-send:", msg)
	os.Exit(1)
}

func readCommands(file string) ([]string, error) {
	f, err := os.Open(file)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var out []string
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		line, _, _ := strings.Cut(sc.Text(), ";")
		if line = strings.TrimSpace(line); line != "" {
			out = append(out, line)
		}
	}
	return out, sc.Err()
}

func findPort() (string, error) {
	var ports []string
	for _, pat := range []string{"/dev/cu.usbmodem*", "/dev/ttyACM*"} {
		m, _ := filepath.Glob(pat)
		ports = append(ports, m...)
	}
	switch len(ports) {
	case 0:
		return "", fmt.Errorf("no USB serial device found; pass -port")
	case 1:
		return ports[0], nil
	default:
		return "", fmt.Errorf("several USB serial devices, pass -port: %s", strings.Join(ports, " "))
	}
}

// session reads complete lines from the port; a read that times out yields ok=false.
type session struct {
	port serial.Port
	acc  []byte
	buf  [512]byte
}

func (s *session) line() (string, bool) {
	for {
		if i := bytes.IndexByte(s.acc, '\n'); i >= 0 {
			line := strings.TrimRight(string(s.acc[:i]), "\r")
			s.acc = s.acc[i+1:]
			return line, true
		}
		n, err := s.port.Read(s.buf[:])
		if err != nil || n == 0 {
			return "", false
		}
		s.acc = append(s.acc, s.buf[:n]...)
	}
}

func (s *session) drain(quiet time.Duration) []string {
	var out []string
	last := time.Now()
	for time.Since(last) < quiet {
		if line, ok := s.line(); ok {
			out = append(out, line)
			last = time.Now()
		}
	}
	return out
}

func (s *session) send(cmd string, timeout time.Duration) (bool, []string) {
	if _, err := s.port.Write([]byte(cmd + "\n")); err != nil {
		return false, []string{"write: " + err.Error()}
	}
	var replies []string
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		line, ok := s.line()
		if !ok {
			continue
		}
		switch {
		case line == "ok":
			return true, replies
		case strings.HasPrefix(line, "error:"):
			return false, append(replies, line)
		default:
			replies = append(replies, line)
		}
	}
	return false, append(replies, fmt.Sprintf("timeout after %s", timeout))
}
