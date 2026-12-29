// Ampwit Server: your own music server for the Ampwit player.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"

	"github.com/grandcat/zeroconf"
	"github.com/skip2/go-qrcode"

	"ampwit-server/internal/codecs"
	"ampwit-server/internal/server"
)

func env(k, or string) string {
	if v := os.Getenv("AMPWIT_" + k); v != "" {
		return v
	}
	return or
}

type list []string

func (l *list) String() string     { return strings.Join(*l, ",") }
func (l *list) Set(v string) error { *l = append(*l, v); return nil }

func main() {
	log.SetFlags(log.LstdFlags)
	host, _ := os.Hostname()
	host, _, _ = strings.Cut(host, ".")
	var extra list
	for _, v := range filepath.SplitList(env("EXTRA", "")) {
		if v != "" {
			extra = append(extra, v)
		}
	}
	data := flag.String("data", env("DATA", "data"), "folder for the database and covers")
	music := flag.String("music", env("MUSIC", ""), "music folder, uploads go here (default <data>/music)")
	listen := flag.String("listen", env("LISTEN", ":8484"), "address to listen on")
	public := flag.String("url", env("URL", ""), "address from outside, e.g. https://music.example.com")
	name := flag.String("name", env("NAME", host), "name shown in the app")
	link := flag.Bool("link", false, "print a new owner link and exit")
	flag.Var(&extra, "extra", "existing collection, read-only (may be repeated)")
	flag.Parse()
	if *music == "" {
		*music = filepath.Join(*data, "music")
	}
	*public = strings.TrimRight(*public, "/")
	if *public != "" && !strings.HasPrefix(*public, "https://") {
		log.Fatal("-url must start with https://: outside your home the connection has to be encrypted")
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := os.MkdirAll(*data, 0o700); err != nil {
		log.Fatal(err)
	}
	c, err := codecs.New(ctx, filepath.Join(*data, "cache"))
	if err != nil {
		log.Fatal(err)
	}
	defer c.Close()
	only, port, err := net.SplitHostPort(*listen)
	if err != nil {
		log.Fatalf("-listen: %v", err)
	}
	addresses := func() []string {
		out := home(port)
		if ip := net.ParseIP(only); only != "" && (ip == nil || !ip.IsUnspecified()) {
			out = nil // reachable by this address only; localhost is of no use to a phone
			if ip != nil && !ip.IsLoopback() {
				out = []string{"http://" + net.JoinHostPort(only, port)}
			}
		}
		if *public != "" {
			out = append(out, *public)
		}
		return out
	}
	s, err := server.New(server.Config{Data: *data, Music: *music, Extra: extra, Name: *name, Addresses: addresses}, c)
	if err != nil {
		log.Fatal(err)
	}
	defer s.Close()

	owned, err := s.HasOwner()
	if err != nil {
		log.Fatal(err)
	}
	if !owned || *link {
		k, err := s.OwnerLink()
		if err != nil {
			log.Fatal(err)
		}
		at := "http://localhost:" + port
		if a := addresses(); len(a) > 0 {
			at = a[0]
		}
		welcome(at + "/#" + k)
	}
	if *link {
		return
	}

	h := &http.Server{Addr: *listen, Handler: s, ReadHeaderTimeout: 10 * time.Second, IdleTimeout: 2 * time.Minute, MaxHeaderBytes: 32 << 10}
	l, err := net.Listen("tcp", *listen)
	if err != nil {
		log.Fatal(err)
	}
	p := l.Addr().(*net.TCPAddr).Port
	if z, err := zeroconf.Register(*name, "_ampwit._tcp", "local.", p, []string{"kind=server", "id=" + s.ID(), "v=1"}, nil); err != nil {
		log.Printf("not announced in the network: %v", err)
	} else {
		defer z.Shutdown()
	}
	go s.Watch(ctx, 10*time.Minute)
	go func() {
		<-ctx.Done()
		wait, stop := context.WithTimeout(context.Background(), 5*time.Second)
		defer stop()
		if h.Shutdown(wait) != nil {
			h.Close()
		}
	}()
	log.Printf("Ampwit Server %s, port %d, music in %s", server.Version, p, *music)
	if err := h.Serve(l); !errors.Is(err, http.ErrServerClosed) {
		log.Print(err)
	}
}

// home returns http addresses inside the house. A container only knows its own network, which phones cannot reach.
func home(port string) (out []string) {
	if _, err := os.Stat("/.dockerenv"); err == nil {
		return nil
	}
	all, _ := net.Interfaces()
	for _, i := range all {
		if i.Flags&net.FlagUp == 0 || i.Flags&net.FlagLoopback != 0 {
			continue
		}
		a, _ := i.Addrs()
		for _, x := range a {
			n, ok := x.(*net.IPNet)
			if !ok || n.IP.To4() == nil {
				continue
			}
			tail := net.IPNet{IP: net.IPv4(100, 64, 0, 0), Mask: net.CIDRMask(10, 32)} // Tailscale
			if n.IP.IsPrivate() || tail.Contains(n.IP) {
				out = append(out, "http://"+net.JoinHostPort(n.IP.String(), port))
			}
		}
	}
	return
}

func welcome(link string) {
	fmt.Printf("\n  Open this link once to become the owner (valid for 24 hours):\n\n  %s\n\n", link)
	if q, err := qrcode.New(link, qrcode.Low); err == nil {
		fmt.Println(q.ToSmallString(false))
	}
}
