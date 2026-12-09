package fixtures

import (
	"context"
	"errors"
	"testing"
	"time"

	"github.com/azerothcore/AzerothGhost/e2e/e2eharness"
	"github.com/azerothcore/AzerothGhost/e2e/fixture"
)

// StoreOpTimeout bounds one fixture store operation issued by a suite.
const StoreOpTimeout = 15 * time.Second

// FailStore fails the test for a fixture store error, as the harness does for its own
// helpers: ErrUnsupported means the backend cannot answer this oracle (Preconditionf,
// "oracle-only"); anything else (ErrNotConfigured, ErrUnavailable, driver errors) is a
// harness failure. what names the operation.
func FailStore(t *testing.T, what string, err error) {
	t.Helper()
	switch {
	case errors.Is(err, fixture.ErrUnsupported):
		e2eharness.Preconditionf(t, "oracle-only: %s: %v", what, err)
	case errors.Is(err, fixture.ErrNotConfigured):
		e2eharness.HarnessFailf(t, "%s: %v; configure the store (E2E_CHAR_DSN, E2E_WORLD_DSN or E2E_CONTROL_ADDR)",
			what, err)
	default:
		e2eharness.HarnessFailf(t, "%s: %v", what, err)
	}
}

// LoadCharacter reads the durable facets f of the character guid from fx's state store:
// what a login starting now would load, never live state, so Save first for an online
// character. Store errors fail the test (FailStore); the only error returned wraps
// fixture.ErrNotFound, which the caller interprets.
func LoadCharacter(t *testing.T, fx *fixture.Fixture, guid uint64, f fixture.Facet) (*fixture.Character, error) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), StoreOpTimeout)
	defer cancel()
	ch, err := fx.StateStore().LoadCharacter(ctx, fixture.GUID(guid), f)
	if err != nil && !errors.Is(err, fixture.ErrNotFound) {
		FailStore(t, "load character", err)
	}
	return ch, err
}

// MustLoadCharacter is LoadCharacter for a character that exists: ErrNotFound fails the
// test as well (HarnessFailf).
func MustLoadCharacter(t *testing.T, fx *fixture.Fixture, guid uint64, f fixture.Facet) *fixture.Character {
	t.Helper()
	ch, err := LoadCharacter(t, fx, guid, f)
	if err != nil {
		e2eharness.HarnessFailf(t, "load character guid=%d: %v", guid, err)
	}
	return ch
}

// QuerySpawns returns the persistent spawns matching q from fx's spawns store, in
// ascending spawn id order. Store errors fail the test (FailStore).
func QuerySpawns(t *testing.T, fx *fixture.Fixture, q fixture.SpawnQuery) []fixture.Spawn {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), StoreOpTimeout)
	defer cancel()
	spawns, err := fx.SpawnsStore().QuerySpawns(ctx, q)
	if err != nil {
		FailStore(t, "query "+q.Kind.String()+" spawns", err)
	}
	return spawns
}
