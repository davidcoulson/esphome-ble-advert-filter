// Host tests for BLEAdvertFilter.
//
// These compile the REAL components/ble_advert_filter/ble_advert_filter.cpp
// against small stubs (tests/stubs/) for the ESPHome APIs it touches, so
// nothing is transcribed and the tests cannot drift from the component. The
// AES behind IRK resolution is an independent implementation, checked here
// against FIPS-197 and the Bluetooth Core spec's own sample data.
//
// tests/run.sh builds this with AddressSanitizer and UBSan, which is what makes
// the payload fuzz at the bottom meaningful: every advert lives in an exactly
// sized heap buffer, so a one-byte overread aborts the run.
//
//   tests/run.sh

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../components/ble_advert_filter/ble_advert_filter.h"
#include "esphome/components/ble_device_base/ble_aes_ccm.h"

using esphome::ble_advert_filter::BLEAdvertFilter;
using esphome::ble_device_base::RawAdvertisement;
using Bytes = std::vector<uint8_t>;

namespace {

int failures = 0;
void check(bool ok, const char *what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok)
    failures++;
}

// ---- address helpers. Top two bits of a random address give its class. ----
constexpr uint8_t PUBLIC = 0, RANDOM = 1;
constexpr uint64_t STATIC_ADDR = 0xC01122334455ULL;      // 11.. static random
constexpr uint64_t NRPA_ADDR = 0x0A1122334455ULL;        // 00.. non-resolvable private
constexpr uint64_t STRANGER_RPA = 0x4A1122334455ULL;     // 01.. resolvable, resolves to nothing here
// Bluetooth Core spec Vol 3 Part H App. D.7: this IRK and prand 708194 give
// hash 0dfbaa, i.e. the RPA 70:81:94:0D:FB:AA.
const char *SPEC_IRK = "ec0234a357c8ad05341010a60a397d9b";
constexpr uint64_t SPEC_RPA = 0x7081940DFBAAULL;

// ---- payload builders ----
Bytes ad(uint8_t type, const Bytes &payload) {
  Bytes out{static_cast<uint8_t>(payload.size() + 1), type};
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}
Bytes operator+(Bytes a, const Bytes &b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}
const Bytes FLAGS = ad(0x01, {0x06});
Bytes apple(uint8_t subtype, size_t extra = 4) {
  Bytes p{0x4C, 0x00, subtype, static_cast<uint8_t>(extra)};  // TLV: subtype, length, value
  p.insert(p.end(), extra, 0xAB);
  return ad(0xFF, p);
}
// The fleet's probe UUID, fde3b150-2f64-43ba-aee9-867f75ee4a6f, and a vendor default.
const char *OUR_UUID = "fde3b1502f6443baaee9867f75ee4a6f";
const Bytes OUR_UUID_BYTES{0xfd, 0xe3, 0xb1, 0x50, 0x2f, 0x64, 0x43, 0xba, 0xae, 0xe9, 0x86, 0x7f, 0x75, 0xee, 0x4a, 0x6f};
const Bytes VENDOR_UUID_BYTES{0xe2, 0xc5, 0x6d, 0xb5, 0xdf, 0xfb, 0x48, 0xd2, 0xb0, 0x60, 0xd0, 0xf5, 0xa7, 0x10, 0x96, 0xe0};
Bytes ibeacon(uint16_t major, uint16_t minor, const Bytes &uuid = Bytes(16, 0x11)) {
  Bytes p{0x4C, 0x00, 0x02, 0x15};
  p.insert(p.end(), uuid.begin(), uuid.end());
  p.push_back(major >> 8); p.push_back(major & 0xff);
  p.push_back(minor >> 8); p.push_back(minor & 0xff);
  p.push_back(0xC5);            // measured power
  return ad(0xFF, p);
}
Bytes uuid16_list(uint16_t u) { return ad(0x03, {static_cast<uint8_t>(u & 0xff), static_cast<uint8_t>(u >> 8)}); }
Bytes name(const std::string &s) { return ad(0x09, Bytes(s.begin(), s.end())); }

struct Probe : BLEAdvertFilter {
  // Lets a test compare verdicts with the pre-gate forced off.
  void disable_gate() { this->min_rssi_gate_ = -127; }
};

struct Fixture {
  esphome::bluetooth_proxy::BluetoothProxy proxy;
  Probe f;
  Fixture() { f.set_parent(&proxy); }
  // The exact-size heap copy is what lets ASan see an overread.
  bool fwd(uint64_t addr, uint8_t type, int8_t rssi, const Bytes &data) {
    std::unique_ptr<uint8_t[]> buf(new uint8_t[data.size()]);
    if (!data.empty())  // an empty vector's data() may be null, which memcpy must not be given
      std::memcpy(buf.get(), data.data(), data.size());
    RawAdvertisement a{addr, buf.get(), static_cast<uint16_t>(data.size()), rssi, type};
    return f.should_forward(a);
  }
};

// The fleet's production config, as of ble-proxy.yaml 2026.09.19.0.
void fleet_config(Fixture &x) {
  x.f.set_rssi_threshold(-75);
  x.f.set_rssi_floor(-90);
  x.f.set_rssi_service_uuid(-90);
  x.f.set_drop_non_resolvable(true);
  x.f.add_blocked_manufacturer(0x004C);
  x.f.set_allow_homekit(true);
  x.f.set_allow_findmy(true);
  x.f.set_findmy_rssi(-85);
  x.f.set_allow_ibeacon(false);
  x.f.add_ibeacon_rule(OUR_UUID, 1, -1, -95);
  x.f.add_allowed_mac(0xE3AC06854000ULL);
  x.f.add_allowed_service_uuid(0xFFF6);
  x.f.add_allowed_service_uuid(0xFEED);
  x.f.add_allowed_service_uuid128("00467768622822724663277478268000");
  x.f.set_irks_hex(SPEC_IRK);
  x.f.setup();
}

}  // namespace

int main() {
  std::printf("== AES and the RPA hash ==\n");
  {
    uint8_t k[16], in[16], out[16];
    for (int i = 0; i < 16; i++) { k[i] = static_cast<uint8_t>(i); in[i] = static_cast<uint8_t>(i * 0x11); }
    esphome::ble_device_base::aes128_encrypt_block(k, in, out);
    const uint8_t want[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    check(std::memcmp(out, want, 16) == 0, "test AES matches FIPS-197 C.1");
  }
  {
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.setup();
    check(x.fwd(SPEC_RPA, RANDOM, -60, FLAGS), "the Bluetooth spec's sample RPA resolves with the spec's IRK (keys are MSB-first hex)");
    check(x.f.get_adv_forwarded_irk() == 1, "and is counted as an IRK match");
    check(!x.fwd(SPEC_RPA ^ 1, RANDOM, -60, FLAGS), "one bit off in the hash does not resolve");
    check(!x.fwd(STRANGER_RPA, RANDOM, -30, FLAGS) && x.f.get_adv_dropped_rpa() == 2,
          "an unresolved RPA is dropped however close it is");
  }
  {
    Fixture x; x.f.setup();  // no IRKs configured
    check(x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS), "with no IRKs, RPAs are not gated at all (upstream behaviour)");
  }
  std::printf("== per-rule forwarded counters and the tracked clock ==\n");
  {
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.add_allowed_mac(STATIC_ADDR); x.f.set_tracked_rssi(-75); x.f.setup();
    esphome::test_millis() = 10000;
    check(!x.f.tracked_seen_within(60000), "nothing tracked heard yet");
    check(x.fwd(0xC0AABBCCDDEEULL, RANDOM, -60, FLAGS) && x.f.get_adv_forwarded_other() == 1,
          "an unclaimed static address is counted as other");
    check(!x.f.tracked_seen_within(60000), "and does not count as tracked");
    check(x.fwd(STATIC_ADDR, RANDOM, -80, FLAGS) && x.f.get_adv_forwarded_mac() == 1,
          "an allowlisted tag is counted as mac");
    check(!x.f.tracked_seen_within(60000), "but below tracked_rssi it is not nearby");
    check(x.fwd(SPEC_RPA, RANDOM, -70, FLAGS) && x.f.tracked_seen_within(60000), "a phone at -70 is nearby");
    esphome::test_millis() = 70000;
    check(x.f.tracked_seen_within(60000), "still nearby 60 s later");
    esphome::test_millis() = 70001;
    check(!x.f.tracked_seen_within(60000), "gone at 60.001 s");
    check(x.fwd(STATIC_ADDR, RANDOM, -75, FLAGS) && x.f.tracked_seen_within(1), "a tag exactly at tracked_rssi is nearby");
    check(x.f.get_adv_forwarded() == x.f.get_adv_forwarded_other() + x.f.get_adv_forwarded_mac() + x.f.get_adv_forwarded_irk(),
          "the per-rule counters sum to forwarded");
  }
  {
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.setup();
    check(x.fwd(0x4C1122334455ULL, PUBLIC, -60, FLAGS), "a PUBLIC address in the RPA bit range (Espressif 4C:..) is never treated as an RPA");
  }

  {
    // ESP-IDF reports a device it is bonded to by its IDENTITY address: type 2
    // (public identity) or 3 (static random identity). Neither is private.
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.set_drop_non_resolvable(true); x.f.setup();
    check(x.fwd(0x4C1122334455ULL, 2, -60, FLAGS), "a bonded device's public identity address (type 2) with a 4C: OUI is not an unresolved RPA");
    check(x.fwd(0x0C1122334455ULL, 2, -60, FLAGS), "nor, with a 0C: OUI, a non-resolvable address");
    check(x.fwd(STATIC_ADDR, 3, -60, FLAGS), "a static random identity address (type 3) passes");
  }

  std::printf("\n== RPA verdict cache ==\n");
  {
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.setup();
    for (int i = 0; i < 50; i++) x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS);
    check(x.f.get_irk_resolutions() == 1 && x.f.get_adv_dropped_rpa() == 50,
          "a stranger's RPA heard 50 times is resolved once, and dropped every time");
    for (int i = 0; i < 50; i++) x.fwd(SPEC_RPA, RANDOM, -60, FLAGS);
    check(x.f.get_irk_resolutions() == 2 && x.f.get_adv_forwarded_irk() == 50,
          "our own RPA is resolved once too, and forwarded every time");
    check(!x.fwd(SPEC_RPA ^ 1, RANDOM, -60, FLAGS) && x.f.get_irk_resolutions() == 3,
          "a neighbouring address is its own entry, not a hit on ours");
  }
  {
    // The stale-verdict case the cache must not get wrong: a phone is "not
    // ours" until its key is added, then must resolve straight away.
    Fixture x; x.f.set_irks_hex("ffeeddccbbaa99887766554433221100"); x.f.setup();
    check(!x.fwd(SPEC_RPA, RANDOM, -60, FLAGS), "before its key is loaded, the spec RPA is somebody else's");
    x.f.set_irks(SPEC_IRK);
    check(x.fwd(SPEC_RPA, RANDOM, -60, FLAGS), "set_irks() empties the cache, so the same address resolves at once");
    x.f.clear_irks();
    x.f.set_irks("ffeeddccbbaa99887766554433221100");
    check(!x.fwd(SPEC_RPA, RANDOM, -60, FLAGS), "and a removed key stops matching at once, not when the entry ages out");
  }
  {
    // Fill the cache past capacity with strangers: the oldest verdict is the
    // one evicted, and every verdict stays correct throughout.
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.setup();
    x.fwd(SPEC_RPA, RANDOM, -60, FLAGS);
    bool all_dropped = true;
    for (uint64_t n = 0; n < BLEAdvertFilter::RPA_CACHE_SIZE; n++)
      all_dropped &= !x.fwd(STRANGER_RPA + n, RANDOM, -60, FLAGS);
    check(all_dropped, "a cache's worth of distinct strangers are all dropped");
    const uint32_t before = x.f.get_irk_resolutions();
    check(x.fwd(SPEC_RPA, RANDOM, -60, FLAGS) && x.f.get_irk_resolutions() == before + 1,
          "our RPA, evicted as the oldest entry, is re-resolved - and still forwarded");
    check(!x.fwd(STRANGER_RPA + BLEAdvertFilter::RPA_CACHE_SIZE - 1, RANDOM, -60, FLAGS) &&
              x.f.get_irk_resolutions() == before + 1,
          "while the newest stranger is still a cache hit");
  }

  std::printf("\n== an unconfigured filter is a no-op ==\n");
  {
    Fixture x; x.f.setup();
    check(x.f.get_min_rssi_gate() == -127, "no gate");
    check(x.fwd(NRPA_ADDR, RANDOM, -127, apple(0x10) + name("anything")), "everything is forwarded, at any strength");
  }

  std::printf("\n== distance: threshold, floor, per-category limits ==\n");
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -75, FLAGS) && !x.fwd(STATIC_ADDR, RANDOM, -76, FLAGS), "threshold is inclusive at the limit");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_allowed_mac(STATIC_ADDR); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -89, FLAGS), "an allowlisted MAC bypasses the threshold");
    check(!x.fwd(STATIC_ADDR, RANDOM, -91, FLAGS) && x.f.get_adv_dropped() == 1, "but not the floor");
  }
  {
    Fixture x; x.f.set_rssi_floor(-90); x.f.setup();  // floor only, no threshold
    check(x.fwd(STATIC_ADDR, RANDOM, -90, FLAGS) && !x.fwd(STATIC_ADDR, RANDOM, -91, FLAGS), "a floor with no threshold works on its own");
    check(x.f.get_min_rssi_gate() == -90, "and the gate follows it");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.set_rssi_irk(-85); x.f.set_irks_hex(SPEC_IRK); x.f.setup();
    check(x.fwd(SPEC_RPA, RANDOM, -84, FLAGS) && !x.fwd(SPEC_RPA, RANDOM, -86, FLAGS), "rssi_irk gives our phones their own, looser limit");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-60); x.f.add_allowed_mac(STATIC_ADDR); x.f.set_rssi_mac_allowlist(-80); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -70, FLAGS), "a floor stricter than a category limit still binds (runtime misconfig)");
  }

  std::printf("\n== allow / block lists ==\n");
  {
    Fixture x; x.f.add_allowed_mac(STATIC_ADDR); x.f.add_blocked_mac(STATIC_ADDR); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -40, FLAGS), "mac_blocklist beats mac_allowlist");
  }
  {
    Fixture x; x.f.add_allowed_mac(STATIC_ADDR); x.f.set_allowlist_exclusive(true); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS) && !x.fwd(STATIC_ADDR + 1, RANDOM, -60, FLAGS), "allowlist_exclusive forwards only allowlisted devices");
  }
  {
    Fixture x; x.f.set_drop_non_resolvable(true); x.f.setup();
    check(!x.fwd(NRPA_ADDR, RANDOM, -60, FLAGS), "drop_non_resolvable drops a non-resolvable private address");
    check(x.fwd(NRPA_ADDR, PUBLIC, -60, FLAGS), "but never a PUBLIC address that merely looks like one (00:.. OUIs exist)");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS), "and never a static random address");
  }
  {
    Fixture x; x.f.set_drop_payloadless(true); x.f.add_allowed_mac(STATIC_ADDR + 1); x.f.setup();
    check(!x.fwd(STATIC_ADDR, PUBLIC, -60, FLAGS), "drop_payloadless drops a flags-only frame");
    check(!x.fwd(STATIC_ADDR, PUBLIC, -60, FLAGS + name("rrn00-de3b04") + ad(0x0A, {0x03})), "and one with only a name and tx power");
    check(x.fwd(STATIC_ADDR, PUBLIC, -60, FLAGS + ad(0xFF, {0x43, 0x88, 0x01})), "but keeps manufacturer data");
    check(x.fwd(STATIC_ADDR, PUBLIC, -60, FLAGS + uuid16_list(0x1234)), "a service UUID list");
    check(x.fwd(STATIC_ADDR, PUBLIC, -60, FLAGS + ad(0x16, {0x34, 0x12, 0x01})), "service data");
    check(x.fwd(STATIC_ADDR + 1, RANDOM, -60, FLAGS), "and a flags-only frame from an allowlisted MAC");
  }
  {
    Fixture x; x.f.add_blocked_name("govee"); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS + name("My GOVEE_H6001")), "name_blocklist is a case-insensitive substring match");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS + name("gove")), "a shorter name does not match a longer needle");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS), "no name, no match");
  }

  std::printf("\n== Apple: blocklist and its carve-outs ==\n");
  {
    Fixture x; fleet_config(x);
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS + apple(0x10)), "Apple manufacturer data is dropped");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS + apple(0x06)), "HomeKit (0x06) is kept");
    check(x.fwd(STATIC_ADDR, RANDOM, -84, FLAGS + apple(0x12, 25)), "FindMy (0x12) is kept, at its own -85 limit, below the -75 threshold");
    check(x.fwd(STATIC_ADDR, RANDOM, -84, FLAGS + apple(0x07, 25)), "AirPods proximity pairing (0x07) rides the same rule");
    check(!x.fwd(STATIC_ADDR, RANDOM, -86, FLAGS + apple(0x12, 25)), "FindMy below its limit is dropped");
    check(x.fwd(STATIC_ADDR, RANDOM, -84, FLAGS + apple(0x12, 2)), "the short near-owner form (0x12, L=2) is FindMy");
    for (const uint8_t sub : {0x12, 0x07}) {
      check(!x.fwd(STATIC_ADDR, RANDOM, -84, ad(0xFF, {0x4C, 0x00, sub})), "a record with no length byte is not FindMy");
      check(!x.fwd(STATIC_ADDR, RANDOM, -84, ad(0xFF, {0x4C, 0x00, sub, 0x19})), "a record declaring 25 bytes and holding none is not FindMy");
      check(!x.fwd(STATIC_ADDR, RANDOM, -84, ad(0xFF, {0x4C, 0x00, sub, 0x01, 0xAB})), "L < 2 is not FindMy");
      check(!x.fwd(STATIC_ADDR, RANDOM, -84, ad(0xFF, {0x4C, 0x00, sub, 0x19, 0xAB})), "a record cut short of its declared length is not FindMy");
    }
    check(x.fwd(SPEC_RPA, RANDOM, -60, FLAGS + apple(0x10)), "OUR phone, resolved by IRK, is protected from the Apple blocklist");
    check(x.fwd(0xE3AC06854000ULL, RANDOM, -89, FLAGS + apple(0x10)), "so is an allowlisted MAC");
  }
  {
    Fixture x; x.f.add_blocked_manufacturer(0x004C); x.f.set_allow_homekit(false); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, apple(0x06)), "allow_homekit: false blocks HAP too");
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, apple(0x12, 25)), "FindMy is blocked unless allow_findmy is on");
  }

  std::printf("\n== runtime setters after setup() ==\n");
  {
    Fixture x; x.f.set_drop_non_resolvable(true); x.f.setup();
    x.f.set_irks_hex(SPEC_IRK);
    check(x.f.get_irk_count() == 1 && x.fwd(SPEC_RPA, RANDOM, -60, FLAGS), "set_irks_hex after setup() takes effect (and clears the cached verdict)");
    check(!x.fwd(NRPA_ADDR, RANDOM, -60, FLAGS + uuid16_list(0xFFF6)), "no UUID allowed yet");
    x.f.add_allowed_service_uuid128("0000fff600001000800000805f9b34fb");
    check(x.fwd(NRPA_ADDR, RANDOM, -60, FLAGS + uuid16_list(0xFFF6)), "add_allowed_service_uuid128 after setup() takes effect");
  }

  std::printf("\n== iBeacon rules ==\n");
  {
    Fixture x; fleet_config(x);
    check(x.fwd(0x246F28AABBCCULL, PUBLIC, -94, FLAGS + ibeacon(1, 1, OUR_UUID_BYTES)), "our probes (our uuid, major 1) are forwarded at -95, overriding the -90 floor");
    check(!x.fwd(0x246F28AABBCCULL, PUBLIC, -96, FLAGS + ibeacon(1, 1, OUR_UUID_BYTES)), "but not below the rule's own limit");
    check(!x.fwd(0x246F28AABBCCULL, PUBLIC, -50, FLAGS + ibeacon(2, 1, OUR_UUID_BYTES)), "another major is still Apple noise");
    Bytes cut = ibeacon(1, 1, OUR_UUID_BYTES); cut.resize(cut.size() - 4); cut[0] -= 4;
    check(!x.fwd(0x246F28AABBCCULL, PUBLIC, -50, FLAGS + cut), "a truncated iBeacon cannot match a major rule");
    Bytes bad_len = ibeacon(1, 1, OUR_UUID_BYTES); bad_len[5] = 0x14;
    check(!x.fwd(0x246F28AABBCCULL, PUBLIC, -50, FLAGS + bad_len), "nor one whose length byte is not 0x15");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_major(1, -95); x.f.add_ibeacon_major_minor(1, 7, -60); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -70, ibeacon(1, 7)) && x.fwd(STATIC_ADDR, RANDOM, -70, ibeacon(1, 8)), "an exact major+minor rule beats the whole-major rule");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_major(1, BLEAdvertFilter::IBEACON_RSSI_INHERIT); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -75, ibeacon(1, 1)) && !x.fwd(STATIC_ADDR, RANDOM, -76, ibeacon(1, 1)), "a rule with no rssi only lifts the blocklist; the threshold still applies");
  }

  std::printf("\n== iBeacon rules scoped by UUID ==\n");
  {
    // Why uuid exists: major 1 alone admits anybody's beacon left on its defaults.
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_major(1, -95); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -94, ibeacon(1, 1, VENDOR_UUID_BYTES)), "an unscoped major rule matches ANY uuid (the behaviour being fixed)");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, 1, -1, -95); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -94, ibeacon(1, 1, OUR_UUID_BYTES)), "uuid + major: our probe is forwarded at its own -95 limit");
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(1, 1, VENDOR_UUID_BYTES)), "somebody else's major 1 is Apple noise again, however close");
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(2, 1, OUR_UUID_BYTES)), "our uuid with another major does not match a uuid+major rule");
    Bytes flipped = OUR_UUID_BYTES; flipped[15] ^= 0x01;
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(1, 1, flipped)), "one bit off in the uuid does not match");
    check(x.f.get_min_rssi_gate() == -95, "the rule still opens the pre-gate to its limit");
  }
  {
    // min_interval: one advert per beacon (minor) per interval, other beacons unaffected.
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, 1, -1, -95, 10000); x.f.setup();
    esphome::test_millis() = 1000;
    check(x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(1, 1, OUR_UUID_BYTES)), "min_interval: the first advert goes through");
    esphome::test_millis() = 1200;
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(1, 1, OUR_UUID_BYTES)), "min_interval: a repeat inside the interval is dropped");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(1, 2, OUR_UUID_BYTES)), "min_interval: another minor has its own clock");
    esphome::test_millis() = 11001;
    check(x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(1, 1, OUR_UUID_BYTES)), "min_interval: after the interval it goes through again");
    esphome::test_millis() = 0;
  }
  {
    // Rules switched off at runtime match nothing and stop holding the gate open; back on, they work again.
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, 1, -1, -95); x.f.set_ibeacon_rules_enabled(false); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(1, 1, OUR_UUID_BYTES)), "rules off: our probe is Apple noise again");
    check(x.f.get_min_rssi_gate() == -75, "rules off: the pre-gate closes to the threshold");
    x.f.set_ibeacon_rules_enabled(true);
    check(x.fwd(STATIC_ADDR, RANDOM, -94, ibeacon(1, 1, OUR_UUID_BYTES)), "rules on again: our probe at its own -95 limit");
    check(x.f.get_min_rssi_gate() == -95, "rules on again: the gate reopens");
    x.f.set_ibeacon_rules_enabled(false);
    check(!x.fwd(STATIC_ADDR, RANDOM, -94, ibeacon(1, 1, OUR_UUID_BYTES)), "and off again");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, -1, -1, -85); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -84, ibeacon(7, 9, OUR_UUID_BYTES)) && !x.fwd(STATIC_ADDR, RANDOM, -84, ibeacon(7, 9, VENDOR_UUID_BYTES)),
          "a uuid-only rule covers every major/minor of that uuid, and nothing else");
  }
  {
    // Most specific wins, whatever order the rules were added in.
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, -1, -1, -90);   // uuid only
    x.f.add_ibeacon_major(1, -60);                  // major only, any uuid
    x.f.add_ibeacon_rule(OUR_UUID, 1, -1, -80);    // uuid + major
    x.f.add_ibeacon_rule(OUR_UUID, 1, 7, -70);     // uuid + major + minor
    x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -69, ibeacon(1, 7, OUR_UUID_BYTES)) && !x.fwd(STATIC_ADDR, RANDOM, -71, ibeacon(1, 7, OUR_UUID_BYTES)), "uuid+major+minor wins (-70)");
    check(x.fwd(STATIC_ADDR, RANDOM, -79, ibeacon(1, 8, OUR_UUID_BYTES)) && !x.fwd(STATIC_ADDR, RANDOM, -81, ibeacon(1, 8, OUR_UUID_BYTES)), "then uuid+major beats an unscoped major (-80, not -60)");
    check(x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(1, 8, VENDOR_UUID_BYTES)) && !x.fwd(STATIC_ADDR, RANDOM, -61, ibeacon(1, 8, VENDOR_UUID_BYTES)), "a foreign uuid falls to the unscoped major rule (-60)");
    check(x.fwd(STATIC_ADDR, RANDOM, -89, ibeacon(5, 5, OUR_UUID_BYTES)), "and our uuid on another major falls to the uuid-only rule (-90)");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule("not-a-uuid", 1, -1, -95);
    x.f.add_ibeacon_rule("fde3b150", 1, -1, -95);
    x.f.add_ibeacon_rule(nullptr, -1, -1, -95);
    x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(1, 1, OUR_UUID_BYTES)), "a rule whose uuid does not parse is dropped - it never widens to 'any uuid'");
    check(x.f.get_min_rssi_gate() == -75, "and contributes nothing to the gate");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(nullptr, 1, 7, -95); x.f.setup();  // still fine: major+minor, any uuid
    Bytes cut = ibeacon(1, 7, OUR_UUID_BYTES); cut.resize(10); cut[0] = 9;
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, cut), "a truncated iBeacon (no full uuid) cannot match");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.add_blocked_manufacturer(0x004C);
    x.f.set_allow_ibeacon(true); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -50, ibeacon(1, 1)), "allow_ibeacon exempts a real iBeacon from the Apple blocklist");
    check(!x.fwd(STATIC_ADDR, RANDOM, -50, apple(0x02, 0)), "but not a bare Apple subtype 0x02 with no iBeacon in it");
  }

  std::printf("\n== service UUID passthrough ==\n");
  {
    Fixture x; fleet_config(x);
    check(x.fwd(NRPA_ADDR, RANDOM, -89, FLAGS + uuid16_list(0xFFF6)), "Matter commissioning from a non-resolvable address is rescued from drop_non_resolvable");
    check(x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS + uuid16_list(0xFFF6)), "and from the unresolved-RPA drop, as documented");
    check(x.f.get_adv_allowed_service_uuid() == 2, "both counted as UUID passthroughs");
    check(!x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS + uuid16_list(0xFD6F)), "an RPA with a UUID we did NOT allowlist is still dropped");
    check(x.fwd(NRPA_ADDR, RANDOM, -60, ad(0x16, {0xED, 0xFE, 0x01, 0x02})), "16-bit service DATA (0x16) matches on its leading UUID");
    check(!x.fwd(NRPA_ADDR, RANDOM, -60, ad(0x16, {0x01, 0x02, 0xED, 0xFE})), "but not on bytes after it");
    Bytes improv_le{0x00, 0x80, 0x26, 0x78, 0x74, 0x27, 0x63, 0x46, 0x72, 0x22, 0x28, 0x62, 0x68, 0x77, 0x46, 0x00};
    check(x.fwd(NRPA_ADDR, RANDOM, -60, ad(0x07, improv_le)), "a 128-bit UUID matches (little-endian on air)");
    Bytes fff6_long{0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0xF6, 0xFF, 0x00, 0x00};
    check(x.fwd(NRPA_ADDR, RANDOM, -60, ad(0x07, fff6_long)), "a SIG short in Base-UUID long form matches its 16-bit entry");
    const uint32_t allowed = x.f.get_adv_allowed_service_uuid();
    check(!x.fwd(NRPA_ADDR, RANDOM, -91, FLAGS + uuid16_list(0xFFF6)), "the floor still bounds the passthrough");
    check(x.f.get_adv_allowed_service_uuid() == allowed, "and one dropped on RSSI is not counted as let through");
  }

  std::printf("\n== runtime IRKs ==\n");
  {
    Fixture x; x.f.add_blocked_manufacturer(0x004C); x.f.setup();
    check(x.f.set_irks("David phone: " + std::string(SPEC_IRK) + "\nDad watch: ffeeddccbbaa99887766554433221100") == 2, "named lines load; hex-letter names are not keys");
    check(x.fwd(SPEC_RPA, RANDOM, -60, apple(0x10)) && !x.fwd(STRANGER_RPA, RANDOM, -60, apple(0x10)), "and take effect immediately");
    check(x.f.set_irks("unavailable") == -1 && x.f.set_irks("") == -1 && x.f.get_irk_count() == 2, "input with no key keeps the current list");
    check(x.f.set_irks(std::string(SPEC_IRK) + "0") == -1, "33 hex digits is not a key");
    check(x.f.set_irks(std::string(SPEC_IRK) + SPEC_IRK) == -1, "two keys run together are rejected, not split");
    check(x.f.set_irks(std::string(SPEC_IRK) + "," + SPEC_IRK) == 1, "duplicates collapse");
    {
      std::string many;
      for (int k = 0; k < 40; k++) {
        char key[40];
        std::snprintf(key, sizeof(key), "%032x,", k + 1);
        many += key;
      }
      check(x.f.set_irks(many) == 32 && x.f.get_irk_count() == BLEAdvertFilter::MAX_RUNTIME_IRKS, "a runtime list is capped at MAX_RUNTIME_IRKS");
    }
    x.f.clear_irks();
    check(x.f.get_irk_count() == 0 && x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS), "clear_irks turns RPA gating off");
  }

  std::printf("\n== runtime mac_allowlist ==\n");
  {
    Fixture x; x.f.set_allowlist_exclusive(true); x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.setup();
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS) && x.f.get_min_rssi_gate() == -75, "exclusive with no list: the tag is dropped, gate at the threshold");
    check(x.f.set_mac_allowlist("Fry: C0:11:22:33:44:55\nLeela: aa:bb:cc:dd:ee:ff") == 2 && x.f.get_mac_allowlist()[0] == STATIC_ADDR,
          "named lines load, either case, first octet most significant");
    check(x.fwd(STATIC_ADDR, RANDOM, -85, FLAGS) && x.f.get_min_rssi_gate() == -90, "and take effect at once, the gate loosened to the floor");
    check(x.f.set_mac_allowlist("unavailable") == -1 && x.f.set_mac_allowlist("") == -1 && x.f.get_mac_allowlist().size() == 2,
          "input with no address keeps the current list");
    check(x.f.set_mac_allowlist("Bed:c0:11:22:33:44:55") == -1, "a label glued to its address is rejected, not trimmed");
    check(x.f.set_mac_allowlist("c0:11:22:33:44:55:66 c0112233445 c0-11-22-33-44-55 c0:11:22:33:4:555") == -1,
          "seven octets, bare hex, dashes and misplaced colons are not addresses");
    check(x.f.set_mac_allowlist("{'Fry': 'c0:11:22:33:44:55', 'again': 'C0:11:22:33:44:55'}") == 1, "a stringified dict works and duplicates collapse");
    {
      std::string many;
      for (int k = 0; k < 40; k++) {
        char mac[24];
        std::snprintf(mac, sizeof(mac), "c0:00:00:00:00:%02x,", k);
        many += mac;
      }
      check(x.f.set_mac_allowlist(many) == 32 && x.f.get_mac_allowlist().size() == BLEAdvertFilter::MAX_RUNTIME_MACS,
            "a runtime list is capped at MAX_RUNTIME_MACS");
    }
    x.f.clear_mac_allowlist();
    check(x.f.get_mac_allowlist().empty() && !x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS) && x.f.get_min_rssi_gate() == -75,
          "clear_mac_allowlist empties it and re-tightens the gate");
  }

  std::printf("\n== the pre-gate ==\n");
  {
    Fixture x; fleet_config(x);
    check(x.f.get_min_rssi_gate() == -95, "fleet config gates at -95 (the iBeacon rule is the loosest)");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.setup();
    check(x.f.get_min_rssi_gate() == -75, "with no allowlists configured the gate tightens to the threshold");
    x.f.add_allowed_mac(STATIC_ADDR);
    check(x.f.get_min_rssi_gate() == -90, "a MAC allowlist opens it to the floor");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.add_allowed_mac(STATIC_ADDR); x.f.setup();
    check(x.f.get_min_rssi_gate() == -127, "a MAC allowlist with no floor is unbounded, so there is no gate");
  }
  {
    // The defect this replaced: the gate was computed once at codegen.
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.add_allowed_mac(STATIC_ADDR); x.f.set_rssi_mac_allowlist(-85); x.f.setup();
    check(x.f.get_min_rssi_gate() == -85, "explicit mac limit -85: gate -85");
    x.f.set_rssi_threshold(-90);  // the Home Assistant number entity, dialled to the floor
    check(x.fwd(STATIC_ADDR + 1, RANDOM, -88, FLAGS), "lowering the threshold at runtime takes effect (the gate follows)");
  }
  {
    Fixture x; x.f.set_rssi_threshold(-75); x.f.set_rssi_floor(-90); x.f.setup();
    x.f.set_irks(SPEC_IRK); x.f.set_rssi_irk(-88);
    check(x.fwd(SPEC_RPA, RANDOM, -87, FLAGS), "IRKs and an irk limit added at runtime open the gate for them");
  }
  {
    // Property: the gate is an optimisation and must never change a verdict.
    std::srand(12345);
    int mismatches = 0, trials = 0;
    const int8_t limits[] = {-127, -95, -90, -85, -80, -75, -60};
    for (int cfg = 0; cfg < 400; cfg++) {
      Fixture a, b;
      for (Fixture *x : {&a, &b}) {
        std::srand(1000 + cfg);
        auto pick = [&] { return limits[std::rand() % 7]; };
        x->f.set_rssi_threshold(pick()); x->f.set_rssi_floor(pick());
        x->f.set_rssi_mac_allowlist(pick()); x->f.set_rssi_irk(pick()); x->f.set_rssi_service_uuid(pick());
        if (std::rand() % 2) x->f.add_allowed_mac(STATIC_ADDR);
        if (std::rand() % 2) x->f.set_irks_hex(SPEC_IRK);
        if (std::rand() % 2) x->f.add_allowed_service_uuid(0xFFF6);
        if (std::rand() % 2) x->f.add_blocked_manufacturer(0x004C);
        if (std::rand() % 2) x->f.add_ibeacon_major(1, std::rand() % 2 ? pick() : BLEAdvertFilter::IBEACON_RSSI_INHERIT);
        if (std::rand() % 2) x->f.add_ibeacon_rule(OUR_UUID, std::rand() % 2 ? 1 : -1, -1, std::rand() % 2 ? pick() : BLEAdvertFilter::IBEACON_RSSI_INHERIT);
        if (std::rand() % 3 == 0) { x->f.set_allow_ibeacon(true); x->f.set_ibeacon_any_rssi(std::rand() % 2 ? pick() : BLEAdvertFilter::IBEACON_RSSI_INHERIT); }
        if (std::rand() % 2) { x->f.set_allow_findmy(true); x->f.set_findmy_rssi(std::rand() % 2 ? pick() : BLEAdvertFilter::IBEACON_RSSI_INHERIT); }
        x->f.set_drop_non_resolvable(std::rand() % 2);
        x->f.setup();
      }
      b.f.disable_gate();
      const uint64_t addrs[] = {STATIC_ADDR, NRPA_ADDR, STRANGER_RPA, SPEC_RPA};
      const Bytes payloads[] = {FLAGS, apple(0x10), apple(0x12, 25), ibeacon(1, 1), ibeacon(2, 2), ibeacon(1, 1, OUR_UUID_BYTES), ibeacon(3, 3, OUR_UUID_BYTES), uuid16_list(0xFFF6)};
      for (uint64_t addr : addrs)
        for (const Bytes &p : payloads)
          for (int rssi = -100; rssi <= -55; rssi += 3) {
            trials++;
            if (a.fwd(addr, RANDOM, static_cast<int8_t>(rssi), p) != b.fwd(addr, RANDOM, static_cast<int8_t>(rssi), p))
              mismatches++;
          }
    }
    std::printf("      (%d verdicts compared across 400 random configs)\n", trials);
    check(mismatches == 0, "the pre-gate never changes a verdict");
  }

  std::printf("\n== counters ==\n");
  {
    Fixture x; fleet_config(x);
    x.fwd(STATIC_ADDR, RANDOM, -60, FLAGS); x.fwd(STATIC_ADDR, RANDOM, -99, FLAGS); x.fwd(STRANGER_RPA, RANDOM, -60, FLAGS);
    check(x.f.get_adv_forwarded() == 1 && x.f.get_adv_dropped() == 2 && x.f.get_adv_dropped_gate() == 1 && x.f.get_adv_dropped_rpa() == 1,
          "forwarded + dropped account for every advert, with gate and RPA subsets");
  }
  {
    Fixture x; x.f.setup();
    check(x.proxy.advertisement_filter_.is_set(), "setup() installs the filter into the proxy's slot");
    RawAdvertisement a{STATIC_ADDR, FLAGS.data(), static_cast<uint16_t>(FLAGS.size()), -60, RANDOM};
    check(x.proxy.advertisement_filter_.should_forward(a), "and the slot reaches should_forward()");
  }

  std::printf("\n== review fixes (2.0.2) ==\n");
  {
    // A phone's rotating address whose random part lands on an Espressif OUI
    // (4C:11:AE here) with a valid hash for its key. allow_espressif used to
    // skip resolution entirely, so the phone was dropped as Apple noise.
    uint8_t k[16], pt[16] = {0}, ct[16];
    esphome::parse_hex(SPEC_IRK, 32, k, 16);
    pt[13] = 0x4C; pt[14] = 0x11; pt[15] = 0xAE;
    esphome::ble_device_base::aes128_encrypt_block(k, pt, ct);
    const uint64_t esp_rpa = (0x4C11AEULL << 24) | (uint64_t(ct[13]) << 16) | (uint64_t(ct[14]) << 8) | ct[15];
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.add_blocked_manufacturer(0x004C); x.f.setup();
    check(x.fwd(esp_rpa, RANDOM, -60, apple(0x10)) && x.f.get_adv_forwarded_irk() == 1,
          "an RPA that looks like an Espressif OUI still resolves to its IRK");
    check(x.fwd(esp_rpa ^ 1, RANDOM, -60, FLAGS), "and an unresolved one is still spared by allow_espressif");
  }
  {
    // ESPHome passes advert + scan response as one buffer; zero padding in the
    // advert used to end the walk, hiding the scan response.
    const Bytes padded = FLAGS + Bytes{0x00, 0x00};
    Fixture x; x.f.set_drop_non_resolvable(true); x.f.add_allowed_service_uuid(0xFFF6); x.f.setup();
    check(x.fwd(NRPA_ADDR, RANDOM, -60, padded + uuid16_list(0xFFF6)),
          "an allowlisted UUID after zero padding (in the scan response) still protects");
    Fixture y; y.f.add_blocked_name("bose"); y.f.setup();
    check(!y.fwd(STATIC_ADDR, RANDOM, -60, padded + name("Bose QC")),
          "and a blocked name after zero padding is still blocked");
  }
  {
    Fixture x; x.f.set_drop_non_resolvable(true);
    x.f.add_allowed_service_uuid128("0000fff600001000800000805f9b34fb"); x.f.setup();
    check(x.fwd(NRPA_ADDR, RANDOM, -60, FLAGS + uuid16_list(0xFFF6)),
          "a short UUID configured in full Base-UUID form matches its 16-bit advert");
    check(!x.fwd(NRPA_ADDR, RANDOM, -60, FLAGS + uuid16_list(0xFFF7)), "and only that UUID");
  }
  {
    // The first iBeacon in the payload matches no rule, a later one does.
    Fixture x; x.f.add_blocked_manufacturer(0x004C);
    x.f.add_ibeacon_rule(OUR_UUID, 1, -1, BLEAdvertFilter::IBEACON_RSSI_INHERIT); x.f.setup();
    check(x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(9, 1, VENDOR_UUID_BYTES) + ibeacon(1, 1, OUR_UUID_BYTES)),
          "a matching iBeacon after a non-matching one is still found");
    const Bytes truncated = ad(0xFF, {0x4C, 0x00, 0x02, 0x15, 0x01, 0x02});
    check(x.fwd(STATIC_ADDR, RANDOM, -60, truncated + ibeacon(1, 1, OUR_UUID_BYTES)),
          "and after a truncated one");
    check(!x.fwd(STATIC_ADDR, RANDOM, -60, ibeacon(9, 1, VENDOR_UUID_BYTES) + ibeacon(2, 1, VENDOR_UUID_BYTES)),
          "while two non-matching iBeacons are still blocked");
  }

  std::printf("\n== service UUID blocklist ==\n");
  {
    // A Fi collar's 128-bit UUID, little-endian on the air.
    const std::vector<uint8_t> FI = ad(0x07, {0xc1, 0x06, 0xec, 0xf0, 0x9a, 0xb4, 0x43, 0xb0, 0xbc, 0xd6, 0x28, 0x25, 0x01, 0x00, 0xb4, 0x57});
    Fixture x; x.f.set_irks_hex(SPEC_IRK); x.f.add_blocked_service_uuid128("57b400012528d6bcb043b49af0ec06c1"); x.f.add_blocked_service_uuid(0xFEED); x.f.setup();
    check(!x.fwd(0xE921C5D52E97ULL, RANDOM, -50, FLAGS + FI), "a blocklisted 128-bit UUID is dropped");
    check(!x.fwd(STATIC_ADDR, PUBLIC, -50, FLAGS + uuid16_list(0xFEED)), "and a blocklisted 16-bit UUID");
    check(!x.fwd(STATIC_ADDR, PUBLIC, -50, FLAGS + ad(0x16, {0xED, 0xFE, 0x01})), "also as service data");
    check(x.fwd(STATIC_ADDR, PUBLIC, -50, FLAGS + uuid16_list(0xFEEC)), "an unlisted UUID is untouched");
    check(x.fwd(SPEC_RPA, RANDOM, -50, FLAGS + FI), "a phone we hold the IRK for is protected from it");
  }
  std::printf("\n== other breakdown keys ==\n");
  {
    using F = esphome::ble_advert_filter::BLEAdvertFilter;
    auto key = [](const std::vector<uint8_t> &p) { return F::other_key(p.data(), p.size()); };
    check(key(FLAGS + ad(0xFF, {0x4C, 0x00, 0x12})) == 0x1004Cu, "manufacturer id keys as mf");
    check(key(FLAGS + uuid16_list(0xFEED)) == 0x2FEEDu, "a 16-bit uuid keys as uuid");
    check(key(FLAGS + ad(0x16, {0xFD, 0xFF, 0x01})) == 0x3FFFDu, "service data keys as svcdata");
    check(key(FLAGS + ad(0x09, {'x'})) == 0, "a name-only advert has no key");
    check(key(FLAGS + ad(0xFF, {0x4C})) == 0, "a short manufacturer field is skipped, not read past");
    Fixture x; x.f.setup();
    esphome::test_millis() = 1;
    for (int i = 0; i < 20; i++)
      check(x.fwd(0xC0AABBCCDDEEULL + i, RANDOM, -60, FLAGS + uuid16_list(0x1000 + i)), "forwarded as other");
    check(x.f.get_adv_forwarded_other() == 20, "tallying never changes the verdict or the counter");
  }
  std::printf("\n== malformed payloads (run under ASan/UBSan) ==\n");
  {
    Fixture x; fleet_config(x);
    x.f.add_blocked_name("x");
    std::srand(99);
    static const uint8_t TYPES[] = {0xFF, 0x03, 0x07, 0x16, 0x21, 0x09};
    static const uint8_t SUBTYPES[] = {0x02, 0x06, 0x07, 0x12};
    for (int n = 0; n < 200000; n++) {
      Bytes p(static_cast<size_t>(std::rand() % 64));
      for (auto &b : p) b = static_cast<uint8_t>(std::rand());
      // Bias towards the structures the walkers care about, with lying lengths.
      if (!p.empty() && n % 3 == 0) { p[0] = static_cast<uint8_t>(std::rand() % 40); if (p.size() > 1) p[1] = TYPES[std::rand() % 6]; }
      if (p.size() > 4 && n % 5 == 0) { p[2] = 0x4C; p[3] = 0x00; p[4] = SUBTYPES[std::rand() % 4]; }
      x.fwd(n % 2 ? NRPA_ADDR : STATIC_ADDR, RANDOM, -60, p);
    }
    x.fwd(STATIC_ADDR, RANDOM, -60, {});
    check(true, "200,000 random and truncated payloads: no overread, no UB");
  }
  {
    // A null payload with a length: every walker enabled, so without the
    // guard in should_forward() this dereferences null under ASan.
    Fixture x; fleet_config(x);
    x.f.add_blocked_name("x");
    RawAdvertisement a{STATIC_ADDR, nullptr, 31, -60, RANDOM};
    check(x.f.should_forward(a), "a null payload with a length is treated as empty, not read");
  }

  std::printf("\n%s\n", failures ? "FAILED" : "all passed");
  return failures ? 1 : 0;
}
