package remotehost

// Country and provider of an address, from CSV files the operator puts on the
// server (no outside service is asked). Both are IPv4 ranges, one per line:
//
//	DN_GEOIP_COUNTRY_CSV  first,last,country        (e.g. db-ip "country lite")
//	DN_GEOIP_ASN_CSV      first,last,number,name    (e.g. db-ip "asn lite")
//
// Without them both read "unknown".

import (
	"encoding/csv"
	"io"
	"net/netip"
	"os"
	"sort"
	"sync"
)

type ipRange struct {
	first, last netip.Addr
	value       string
}

type geoFile struct {
	path  string
	field int // the column of the value
	once  sync.Once
	rows  []ipRange
}

func (g *geoFile) load() {
	f, err := os.Open(g.path)
	if err != nil {
		return
	}
	defer func() { _ = f.Close() }()
	r := csv.NewReader(f)
	r.FieldsPerRecord = -1
	for {
		rec, err := r.Read()
		if err == io.EOF {
			break
		}
		if err != nil || len(rec) <= g.field {
			continue
		}
		a, err1 := netip.ParseAddr(rec[0])
		b, err2 := netip.ParseAddr(rec[1])
		if err1 != nil || err2 != nil || !a.Is4() || !b.Is4() {
			continue
		}
		g.rows = append(g.rows, ipRange{a, b, clean(rec[g.field], 80)})
	}
	sort.Slice(g.rows, func(i, j int) bool { return g.rows[i].first.Less(g.rows[j].first) })
}

func (g *geoFile) lookup(ip string) string {
	if g == nil || g.path == "" {
		return "unknown"
	}
	g.once.Do(g.load)
	a, err := netip.ParseAddr(ip)
	if err != nil {
		return "unknown"
	}
	i := sort.Search(len(g.rows), func(i int) bool { return a.Less(g.rows[i].first) })
	if i == 0 || g.rows[i-1].last.Less(a) || g.rows[i-1].value == "" {
		return "unknown"
	}
	return g.rows[i-1].value
}

// Geo looks addresses up in the operator's files.
type Geo struct{ country, provider *geoFile }

func NewGeo(countryCSV, asnCSV string) Geo {
	return Geo{country: &geoFile{path: countryCSV, field: 2}, provider: &geoFile{path: asnCSV, field: 3}}
}

func (g Geo) Lookup(ip string) (country, provider string) {
	return g.country.lookup(ip), g.provider.lookup(ip)
}
