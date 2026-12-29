// dns-proxy answers DNS queries over UDP and TCP from a zone file, a cache, and an
// upstream server.
//
//	dns-proxy -listen 127.0.0.1:5353 -zone zones/local.zone -upstream 127.0.0.1:5300
package main

import (
	"flag"
	"fmt"
	"log"
	"net"
	"os"
	"os/signal"
	"syscall"

	"brgen.sample/dnsproxy/internal/cache"
	"brgen.sample/dnsproxy/internal/proxy"
	"brgen.sample/dnsproxy/internal/zone"
)

func main() {
	listen := flag.String("listen", "127.0.0.1:5353", "address to listen on (UDP and TCP); only loopback is allowed")
	zoneFile := flag.String("zone", "", "zone file of the names answered here")
	upstream := flag.String("upstream", "", "upstream DNS server host:port (empty: answer only from the zone)")
	cacheSize := flag.Int("cache", 10000, "number of responses kept in the cache (0: no cache)")
	quiet := flag.Bool("q", false, "no log")
	flag.Parse()

	host, _, err := net.SplitHostPort(*listen)
	if err != nil {
		log.Fatalf("-listen: %v", err)
	}
	if ip := net.ParseIP(host); ip == nil || !ip.IsLoopback() {
		log.Fatalf("-listen: %s is not a loopback address", host)
	}
	cfg := proxy.Config{Upstream: *upstream}
	if !*quiet {
		cfg.Logger = log.New(os.Stderr, "dns-proxy: ", log.LstdFlags)
	}
	if *zoneFile != "" {
		z, err := zone.LoadFile(*zoneFile)
		if err != nil {
			log.Fatal(err)
		}
		cfg.Zone = z
	}
	if *cacheSize > 0 {
		cfg.Cache = cache.New(*cacheSize)
	}
	s := proxy.New(cfg)
	addr, err := s.Listen(*listen)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Fprintf(os.Stderr, "dns-proxy: listening on %s (udp, tcp)\n", addr)
	sig := make(chan os.Signal, 1)
	signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
	<-sig
	s.Close()
}
