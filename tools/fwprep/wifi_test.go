// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestSyncWifiServiceMissingFile(t *testing.T) {
	if err := syncWifiService(t.TempDir(), true); err != nil {
		t.Fatalf("missing preferences.plist should be a no-op: %v", err)
	}
}

func TestJobKeepsDNSWithInvalidWifiPreferences(t *testing.T) {
	root := t.TempDir()
	cache := filepath.Join(root, "System/Library/xpc/launchd.plist")
	prefs := filepath.Join(root, scPrefsRelPath)
	daemon := filepath.Join(root, "usr/libexec/idroid-dns")
	for _, path := range []string{cache, prefs, daemon} {
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	mdns := map[string]any{"MachServices": map[string]any{"com.apple.dnssd.service": true}}
	if err := writePlist(cache, map[string]any{"LaunchDaemons": map[string]any{mdnsJobKey: mdns}}); err != nil {
		t.Fatal(err)
	}
	// First boot has no preferences. Install the DNS bridge on the next boot,
	// when the launchd cache is already current and only ensureOwnJobs updates it.
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(daemon, nil, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(prefs, []byte("bplist00"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err == nil {
		t.Fatal("expected an error for a truncated plist")
	}
	if err := jobCmd([]string{"-root", root}); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(cache)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		t.Fatal(err)
	}
	if doc["LaunchDaemons"].(map[string]any)[dnsJobKey] == nil {
		t.Fatal("invalid Wi-Fi preferences prevented DNS registration")
	}
	if got, err := os.ReadFile(prefs); err != nil || string(got) != "bplist00" {
		t.Fatal("invalid Wi-Fi preferences were overwritten")
	}
}

func TestSyncWifiServiceAddIdempotentAndRemove(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, scPrefsRelPath)
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	const existingID = "18F9EAB2-7470-4BC1-9C82-A6EB47982190"
	const setID = "F9010AE2-1709-456F-BAF5-E721C802085C"
	initial := map[string]any{
		"CurrentSet": "/Sets/" + setID,
		"NetworkServices": map[string]any{
			existingID: map[string]any{
				"IPv4": map[string]any{"ConfigMethod": "DHCP"},
				"Interface": map[string]any{
					"DeviceName":      "en0",
					"Hardware":        "AirPort",
					"Type":            "Ethernet",
					"UserDefinedName": "Wi-Fi",
				},
				"UserDefinedName": "Wi-Fi",
			},
		},
		"Sets": map[string]any{
			setID: map[string]any{
				"Network": map[string]any{
					"Global": map[string]any{
						"IPv4": map[string]any{
							"ServiceOrder": []any{existingID},
						},
					},
					"Service": map[string]any{
						existingID: map[string]any{"__LINK__": "/NetworkServices/" + existingID},
					},
				},
			},
		},
	}
	if err := writePlist(path, initial); err != nil {
		t.Fatal(err)
	}

	if err := syncWifiService(root, true); err != nil {
		t.Fatalf("enable failed: %v", err)
	}
	readDoc := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		doc := map[string]any{}
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc
	}
	doc := readDoc()
	services := doc["NetworkServices"].(map[string]any)
	svc, ok := services[wifiServiceID].(map[string]any)
	if !ok {
		t.Fatalf("missing NetworkServices/%s", wifiServiceID)
	}
	iface := svc["Interface"].(map[string]any)
	if iface["DeviceName"] != "en0" || iface["Hardware"] != "AirPort" || iface["Type"] != "Ethernet" {
		t.Fatalf("unexpected Interface: %#v", iface)
	}
	netMap := doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)
	link := netMap["Service"].(map[string]any)[wifiServiceID].(map[string]any)
	if link["__LINK__"] != "/NetworkServices/"+wifiServiceID {
		t.Fatalf("unexpected link: %#v", link)
	}
	order := netMap["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	wantOrder := []any{wifiServiceID, existingID}
	if !reflect.DeepEqual(order, wantOrder) {
		t.Fatalf("ServiceOrder = %#v, want %#v", order, wantOrder)
	}

	// Second call is a no-op.
	st1, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatalf("second enable failed: %v", err)
	}
	st2, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if !st1.ModTime().Equal(st2.ModTime()) {
		t.Fatalf("expected idempotent no-op without rewrite")
	}

	// Between boots iOS can store more than the initial interface dictionary.
	svc["DNS"] = map[string]any{"SearchDomains": []any{"example.invalid"}}
	svc["Proxies"] = map[string]any{"ExceptionsList": []any{"example.invalid"}}
	svc["UserDefinedName"] = "My link"
	iface["UserDefinedName"] = "My interface"
	iface["Hardware"] = "Ethernet"
	if err := writePlist(path, doc); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(path, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := syncWifiService(root, true); err != nil {
		t.Fatal(err)
	}
	if st, err := os.Stat(path); err != nil || st.Mode().Perm() != 0o600 {
		t.Fatal("refresh changed the permissions of preferences.plist")
	}
	iface["Hardware"] = "AirPort"
	got := readDoc()["NetworkServices"].(map[string]any)[wifiServiceID]
	if !reflect.DeepEqual(got, svc) {
		t.Fatalf("service after refresh = %#v, want %#v", got, svc)
	}

	// Removal restores the original service set and order.
	if err := syncWifiService(root, false); err != nil {
		t.Fatalf("remove failed: %v", err)
	}
	doc = readDoc()
	if _, exists := doc["NetworkServices"].(map[string]any)[wifiServiceID]; exists {
		t.Fatalf("NetworkServices/%s not removed", wifiServiceID)
	}
	netMap = doc["Sets"].(map[string]any)[setID].(map[string]any)["Network"].(map[string]any)
	if _, exists := netMap["Service"].(map[string]any)[wifiServiceID]; exists {
		t.Fatalf("Service/%s not removed", wifiServiceID)
	}
	order = netMap["Global"].(map[string]any)["IPv4"].(map[string]any)["ServiceOrder"].([]any)
	if !reflect.DeepEqual(order, []any{existingID}) {
		t.Fatalf("ServiceOrder after remove = %#v, want [%s]", order, existingID)
	}
}
