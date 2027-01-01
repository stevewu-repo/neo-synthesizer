// Copyright 2026 Steve Wu
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "test_framework.hpp"

#include "neo/ir/design.hpp"
#include "neo/ir/printer.hpp"
#include "neo/ir/verifier.hpp"

using namespace neo::ir;

NEO_TEST(sigspec_concat_slice_and_pack) {
    SigSpec a = SigSpec::wire(0, 4, 0);
    SigSpec b = SigSpec::wire(0, 4, 4);
    SigSpec ab = a;
    ab.append(b);

    // Adjacent slices of the same wire should automatically pack into one chunk.
    NEO_EXPECT_EQ(ab.width(), 8u);
    NEO_EXPECT_EQ(ab.chunks().size(), 1u);
    NEO_EXPECT_EQ(ab.chunks()[0].offset, 0u);
    NEO_EXPECT_EQ(ab.chunks()[0].width, 8u);

    SigSpec mid = ab.slice(2, 4);
    NEO_EXPECT_EQ(mid.width(), 4u);
    NEO_EXPECT_EQ(mid.chunks()[0].offset, 2u);

    SigSpec c = SigSpec::constant(0b1010, 4);
    SigSpec mixed = SigSpec::concat_msb_first({c, mid}); // {4'b1010, w0[5:2]}
    NEO_EXPECT_EQ(mixed.width(), 8u);
    NEO_EXPECT_EQ(mixed.chunks().size(), 2u);
    NEO_EXPECT(mixed.bit(7).is_const());
    NEO_EXPECT_EQ(mixed.bit(7).constant, Bit::One);
    NEO_EXPECT_EQ(mixed.bit(6).constant, Bit::Zero);
    NEO_EXPECT(mixed.bit(0).is_wire());
    NEO_EXPECT_EQ(mixed.bit(0).offset, 2u);
}

NEO_TEST(ir_verifier_detects_width_mismatch) {
    Design d;
    Module& m = d.add_module("bad_mod");
    auto a = m.add_wire("a", 4, PortDir::Input);
    auto b = m.add_wire("b", 8, PortDir::Output);
    m.connect(m.wire_sig(b), m.wire_sig(a));

    auto vr = verify(d);
    NEO_EXPECT(!vr.ok);
    NEO_EXPECT(!vr.errors.empty());
}

NEO_TEST(ir_printer_roundtrip_readability) {
    Design d;
    Module& m = d.add_module("inv4");
    d.top_module = m.id;
    auto a = m.add_wire("a", 4, PortDir::Input);
    auto y = m.add_wire("y", 4, PortDir::Output);
    m.add_cell("u_not", CellKind::Not, {{"A", m.wire_sig(a)}, {"Y", m.wire_sig(y)}});

    auto vr = verify(d);
    NEO_EXPECT(vr.ok);

    std::string text = dump_ir(d);
    NEO_EXPECT(text.find("module inv4") != std::string::npos);
    NEO_EXPECT(text.find("cell $not u_not") != std::string::npos);
}
