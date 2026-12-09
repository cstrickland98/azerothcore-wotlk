module github.com/azerothcore/azerothcore-wotlk/e2e

go 1.26.0

require (
	github.com/azerothcore/AzerothGhost v1.0.8
	github.com/go-sql-driver/mysql v1.10.0
)

require filippo.io/edwards25519 v1.2.0 // indirect

// Pinned to the AzerothGhost fork github.com/cstrickland98/AzerothGhost, branch wn/fixture
// at 3b30bdd (v1.0.8 + the fixture stores; module path stays github.com/azerothcore/AzerothGhost;
// Go 1.26). The fork has no tags, so the pin is a v0.0.0 pseudo-version of that commit.
// Local co-dev: go.work (gitignored). CI: go mod download from this pin.
replace github.com/azerothcore/AzerothGhost => github.com/cstrickland98/AzerothGhost v0.0.0-20261209202347-3b30bdd54707
