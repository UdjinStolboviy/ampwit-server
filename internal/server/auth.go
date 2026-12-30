package server

import (
	"bytes"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"database/sql"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode/utf8"
)

// Access in one paragraph. A link is <address>/#<key>; it lives for a day and is exchanged for a device with its own key.
// Apps never send that key again: they sign every request with it (see sign), so a stranger who answers at the home address
// in another network learns nothing useful. Browsers get an HttpOnly cookie instead.

type Role string

const (
	Listen Role = "listen"
	Add    Role = "add"
	Owner  Role = "owner"
)

var rank = map[Role]int{Listen: 1, Add: 2, Owner: 3}

const (
	linkLife   = 24 * time.Hour
	askLife    = 5 * time.Minute
	maxAsks    = 5
	maxSigned  = 48 * time.Hour // a signature may not promise more
	cookieName = "ampwit"
	maxBody    = 9 << 20

	console = "owner" // the person who can read the server's console
)

type Device struct {
	ID      string `json:"id"`
	Name    string `json:"name"`
	Kind    string `json:"kind"`
	Role    Role   `json:"role"`
	Created int64  `json:"created"`
	Seen    int64  `json:"seen"`
	Person  string `json:"-"` // whose it is, see state.go
	key     []byte
}

// ask is a phone that has the address but no link: the owner allows it on the server's page.
type ask struct {
	id, secret, name, code string
	expires                time.Time
	denied                 bool
	device                 *Device
}

type access struct {
	db   *sql.DB
	now  func() time.Time
	mu   sync.Mutex
	asks map[string]*ask
}

func token(n int) string {
	b := make([]byte, n)
	rand.Read(b)
	return base64.RawURLEncoding.EncodeToString(b)
}
func hashOf(s string) string { h := sha256.Sum256([]byte(s)); return hex.EncodeToString(h[:]) }

// sign: base64url(HMAC-SHA256(key, "METHOD\npath?query\nexpires\nsha256(body)")).
func sign(key []byte, method, target, expires string, body []byte) string {
	h := sha256.Sum256(body)
	m := hmac.New(sha256.New, key)
	fmt.Fprintf(m, "%s\n%s\n%s\n%x", method, target, expires, h)
	return base64.RawURLEncoding.EncodeToString(m.Sum(nil))
}

// link: an empty person means "somebody new".
func (a *access) link(role Role, person string, once bool) (string, error) {
	k := token(24)
	if _, err := a.db.Exec("DELETE FROM links WHERE expires < ?", a.now().Unix()); err != nil {
		return "", err
	}
	_, err := a.db.Exec("INSERT INTO links (hash, role, expires, once, person) VALUES (?, ?, ?, ?, ?)", hashOf(k), role, a.now().Add(linkLife).Unix(), once, person)
	return k, err
}
func (a *access) hasOwner() (n bool, err error) {
	err = a.db.QueryRow("SELECT EXISTS (SELECT 1 FROM devices WHERE role = 'owner')").Scan(&n)
	return
}

func cleanName(s string) string {
	s = strings.TrimSpace(strings.Map(func(r rune) rune {
		if r < 32 || r == 127 || r == utf8.RuneError {
			return -1
		}
		return r
	}, s))
	if r := []rune(s); len(r) > 60 {
		s = string(r[:60])
	}
	if s == "" {
		return "?"
	}
	return s
}
func (a *access) add(q interface {
	Exec(string, ...any) (sql.Result, error)
}, name, kind string, role Role, person string) (*Device, error) {
	if kind != "web" {
		kind = "app"
	}
	key := make([]byte, 32)
	rand.Read(key)
	now := a.now().Unix()
	d := &Device{ID: token(9), Name: cleanName(name), Kind: kind, Role: role, Created: now, Seen: now, Person: person, key: key}
	if d.Person == "" {
		d.Person = d.ID
	}
	_, err := q.Exec("INSERT INTO devices (id, name, kind, role, key, created, seen, person) VALUES (?, ?, ?, ?, ?, ?, ?, ?)", d.ID, d.Name, d.Kind, d.Role, d.key, d.Created, d.Seen, d.Person)
	return d, err
}

var errDenied = errors.New("denied")

func (a *access) claim(link, name, kind string) (*Device, error) {
	tx, err := a.db.Begin()
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	var role Role
	var person string
	var once bool
	h := hashOf(link)
	if err = tx.QueryRow("SELECT role, once, person FROM links WHERE hash = ? AND expires >= ?", h, a.now().Unix()).Scan(&role, &once, &person); err == sql.ErrNoRows {
		return nil, errDenied
	} else if err != nil {
		return nil, err
	}
	if once {
		if _, err = tx.Exec("DELETE FROM links WHERE hash = ?", h); err != nil {
			return nil, err
		}
	}
	d, err := a.add(tx, name, kind, role, person)
	if err != nil {
		return nil, err
	}
	return d, tx.Commit()
}

// newAsk returns nil when too many phones are waiting already.
func (a *access) newAsk(name string) *ask {
	a.mu.Lock()
	defer a.mu.Unlock()
	for id, x := range a.asks {
		if a.now().After(x.expires) {
			delete(a.asks, id)
		}
	}
	if len(a.asks) >= maxAsks {
		return nil
	}
	var n [2]byte
	rand.Read(n[:])
	x := &ask{id: token(9), secret: token(24), name: cleanName(name), code: fmt.Sprintf("%04d", (int(n[0])<<8|int(n[1]))%10000), expires: a.now().Add(askLife)}
	a.asks[x.id] = x
	return x
}
func (a *access) answer(id string, role Role, person string) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	x := a.asks[id]
	if x == nil || a.now().After(x.expires) || x.device != nil || x.denied {
		return errDenied
	}
	if rank[role] == 0 {
		x.denied = true
		return nil
	}
	d, err := a.add(a.db, x.name, "app", role, person)
	if err == nil {
		x.device = d
	}
	return err
}

// take hands the device over once.
func (a *access) take(id, secret string) (d *Device, denied bool) {
	a.mu.Lock()
	defer a.mu.Unlock()
	x := a.asks[id]
	if x == nil || a.now().After(x.expires) || subtle.ConstantTimeCompare([]byte(x.secret), []byte(secret)) != 1 {
		return nil, true
	}
	if x.device != nil || x.denied {
		delete(a.asks, id)
	}
	return x.device, x.denied
}

func (a *access) device(id string) (*Device, error) {
	d := &Device{}
	err := a.db.QueryRow("SELECT id, name, kind, role, key, created, seen, person FROM devices WHERE id = ?", id).Scan(&d.ID, &d.Name, &d.Kind, &d.Role, &d.key, &d.Created, &d.Seen, &d.Person)
	if err == sql.ErrNoRows {
		return nil, errDenied
	}
	return d, err
}

// who finds the device behind a request. It reads the body, because the signature covers it.
func (a *access) who(r *http.Request) (*Device, error) {
	var d *Device
	var err error
	if v, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Ampwit "); ok {
		p := strings.Split(v, ":")
		if len(p) != 3 {
			return nil, errDenied
		}
		until, bad := strconv.ParseInt(p[1], 10, 64)
		now := a.now()
		if bad != nil || until < now.Unix() || until > now.Add(maxSigned).Unix() {
			return nil, errDenied
		}
		if d, err = a.device(p[0]); err != nil {
			return nil, err
		}
		var body []byte
		if r.Body != nil {
			if body, err = io.ReadAll(io.LimitReader(r.Body, maxBody+1)); err != nil || len(body) > maxBody {
				return nil, errDenied
			}
			r.Body = io.NopCloser(bytes.NewReader(body))
		}
		// Pieces of a file are not hashed one by one: the address names the SHA-256 of the whole, and it is checked at the end.
		if r.Method == "PUT" && (strings.HasPrefix(r.URL.Path, "/v1/uploads/") || strings.HasPrefix(r.URL.Path, "/v1/state/")) {
			body = nil
		}
		if d.Kind != "app" || !hmac.Equal([]byte(sign(d.key, r.Method, r.URL.RequestURI(), p[1], body)), []byte(p[2])) {
			return nil, errDenied
		}
	} else if c, e := r.Cookie(cookieName); e == nil {
		id, key, _ := strings.Cut(c.Value, ".")
		if d, err = a.device(id); err != nil {
			return nil, err
		}
		if d.Kind != "web" || subtle.ConstantTimeCompare([]byte(base64.RawURLEncoding.EncodeToString(d.key)), []byte(key)) != 1 {
			return nil, errDenied
		}
		// The cookie is SameSite=Strict; this also stops other ports of the same host.
		if s := r.Header.Get("Sec-Fetch-Site"); r.Method != http.MethodGet && r.Method != http.MethodHead && s != "" && s != "same-origin" {
			return nil, errDenied
		}
		if o := r.Header.Get("Origin"); o != "" && o != "http://"+r.Host && o != "https://"+r.Host {
			return nil, errDenied
		}
	} else {
		return nil, errDenied
	}
	if now := a.now().Unix(); now-d.Seen > 3600 {
		a.db.Exec("UPDATE devices SET seen = ? WHERE id = ?", now, d.ID)
	}
	return d, nil
}
