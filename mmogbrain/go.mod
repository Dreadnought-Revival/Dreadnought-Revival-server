module github.com/Dreadnought-Revival/Dreadnought-Revival-server/mmogbrain

go 1.26.0

toolchain go1.27.5

require (
	github.com/golang-jwt/jwt/v5 v5.4.0
	github.com/google/uuid v1.6.0
	github.com/gorilla/mux v1.8.1
	github.com/mattn/go-sqlite3 v1.14.55
	github.com/sirupsen/logrus v1.10.2
	github.com/skip2/go-qrcode v0.0.0-20200617195104-da1b6568686e
)

require (
	github.com/beorn7/perks v1.0.1 // indirect
	github.com/cespare/xxhash/v2 v2.3.0 // indirect
	github.com/munnerz/goautoneg v0.0.0-20191010083416-a7dc8b61c822 // indirect
	github.com/prometheus/client_model v0.6.3 // indirect
	github.com/prometheus/common v0.72.0 // indirect
	github.com/prometheus/procfs v0.22.0 // indirect
	google.golang.org/protobuf v1.36.12 // indirect
)

require (
	github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared v0.0.0
	github.com/prometheus/client_golang v1.25.0
	golang.org/x/sys v0.51.0
)

replace github.com/Dreadnought-Revival/Dreadnought-Revival-server/shared => ../shared
