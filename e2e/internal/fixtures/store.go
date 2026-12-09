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
// helpers and with its wording: ErrUnsupported means the backend cannot answer this oracle
// (Preconditionf, "oracle-only"); anything else (ErrNotConfigured, ErrUnavailable, driver
// errors) is a harness failure. store is the store the operation needs (fixture.StoreState,
// StoreSpawns or StoreAccounts) and what names the operation.
func FailStore(t *testing.T, store, what string, err error) {
	t.Helper()
	switch {
	case errors.Is(err, fixture.ErrUnsupported):
		e2eharness.Preconditionf(t, "oracle-only: %s: %v", what, err)
	case errors.Is(err, fixture.ErrNotConfigured):
		e2eharness.HarnessFailf(t, "%s: needs the %s store (%v); %s", what, store, err, storeHint(store))
	default:
		e2eharness.HarnessFailf(t, "%s: %v", what, err)
	}
}

// storeHint names the settings that configure store (as the harness's own hint).
func storeHint(store string) string {
	switch store {
	case fixture.StoreAccounts:
		return "set E2E_AUTH_DSN, or set E2E_CONTROL_ADDR with E2E_AUTH_DSN empty"
	case fixture.StoreState:
		return "set E2E_CHAR_DSN or E2E_CONTROL_ADDR, or skip this test with the sql tag"
	case fixture.StoreSpawns:
		return "set E2E_WORLD_DSN or E2E_CONTROL_ADDR, or skip this test with the sql tag"
	}
	return "configure it"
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
		FailStore(t, fixture.StoreState, "load character", err)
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
		FailStore(t, fixture.StoreSpawns, "query "+q.Kind.String()+" spawns", err)
	}
	return spawns
}
