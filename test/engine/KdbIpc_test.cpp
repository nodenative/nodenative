// The IPC of kdb+ (KdbIpc): the objects of q's messages read and written byte for byte as q does, compressed and
// expanded as q does, and the messages that aren't q's refused

#include "../../src/engine/KdbIpc.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <list>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace native::engine::kdb;
using namespace std::string_view_literals;

namespace {

struct Example {
  std::string_view expression;
  std::string_view hex;
};

// q expressions and the objects that q serializes them to, without the header of their message: from the tests of
// qPython (github.com/exxeleron/qPython, tests/QExpressions3.out and QCompressedExpressions3.out, Apache License 2.0).
// The compressed ones start with the size of the message they expand to.
const Example Examples[] = {
    {R"q(1+`)q", "807479706500"},
    {R"q(1)q", "F90100000000000000"},
    {R"q(1i)q", "FA01000000"},
    {R"q(-234h)q", "FB16FF"},
    {R"q(0b)q", "FF00"},
    {R"q(1b)q", "FF01"},
    {R"q(0x2a)q", "FC2A"},
    {R"q(89421099511627575j)q", "F937BFD02704B03D01"},
    {R"q(3.234)q", "F7AC1C5A643BDF0940"},
    {R"q(5.5e)q", "F80000B040"},
    {R"q("0")q", "F630"},
    {R"q("abc")q", "0A0003000000616263"},
    {R"q("")q", "0A0000000000"},
    {R"q("quick brown fox jumps over a lazy dog")q",
     "0A0025000000717569636B2062726F776E20666F78206A756D7073206F7665722061206C617A7920646F67"},
    {R"q(`abc)q", "F561626300"},
    {R"q(`quickbrownfoxjumpsoveralazydog)q", "F5717569636B62726F776E666F786A756D70736F766572616C617A79646F6700"},
    {R"q(2000.01.04D05:36:57.600)q", "F400C0CAFA20FE0000"},
    {R"q(2001.01m)q", "F30C000000"},
    {R"q(2001.01.01)q", "F26E010000"},
    {R"q(2000.05.01)q", "F279000000"},
    {R"q(2000.01.04T05:36:57.600)q", "F1AC1C5A643BDF0940"},
    {R"q(0D05:36:57.600)q", "F000C0DD4663120000"},
    {R"q(12:01)q", "EFD1020000"},
    {R"q(12:05:00)q", "EEECA90000"},
    {R"q(12:04:59.123)q", "ED73BE9702"},
    {R"q(0x00)q", "FC00"},
    {R"q(0Nh)q", "FB0080"},
    {R"q(0N)q", "F90000000000000080"},
    {R"q(0Ni)q", "FA00000080"},
    {R"q(0Nj)q", "F90000000000000080"},
    {R"q(0Ne)q", "F80000C07F"},
    {R"q(0n)q", "F7000000000000F87F"},
    {R"q(" ")q", "F620"},
    {R"q(`)q", "F500"},
    {R"q(0Np)q", "F40000000000000080"},
    {R"q(0Nm)q", "F300000080"},
    {R"q(0Nd)q", "F200000080"},
    {R"q(0Nz)q", "F1000000000000F87F"},
    {R"q(0Nn)q", "F00000000000000080"},
    {R"q(0Nu)q", "EF00000080"},
    {R"q(0Nv)q", "EE00000080"},
    {R"q(0Nt)q", "ED00000080"},
    {R"q(())q", "000000000000"},
    {R"q((0b;1b;0b))q", "010003000000000100"},
    {R"q((0x01;0x02;0xff))q", "0400030000000102FF"},
    {R"q((1h;2h;3h))q", "050003000000010002000300"},
    {R"q((1h;0Nh;3h))q", "050003000000010000800300"},
    {R"q(1 2 3)q", "070003000000010000000000000002000000000000000300000000000000"},
    {R"q(1 0N 3)q", "070003000000010000000000000000000000000000800300000000000000"},
    {R"q((1i;2i;3i))q", "060003000000010000000200000003000000"},
    {R"q((1i;0Ni;3i))q", "060003000000010000000000008003000000"},
    {R"q((1j;2j;3j))q", "070003000000010000000000000002000000000000000300000000000000"},
    {R"q((1j;0Nj;3j))q", "070003000000010000000000000000000000000000800300000000000000"},
    {R"q((5.5e; 8.5e))q", "0800020000000000B04000000841"},
    {R"q((5.5e; 0Ne))q", "0800020000000000B0400000C07F"},
    {R"q(3.23 6.46)q", "090002000000D7A3703D0AD70940D7A3703D0AD71940"},
    {R"q(3.23 0n)q", "090002000000D7A3703D0AD70940000000000000F87F"},
    {R"q((1;`bcd;"0bc";5.5e))q", "000004000000F90100000000000000F5626364000A0003000000306263F80000B040"},
    {R"q((42;::;`foo))q", "000003000000F92A000000000000006500F5666F6F00"},
    {R"q((1;2h;3.234;"4"))q", "000004000000F90100000000000000FB0200F7AC1C5A643BDF0940F634"},
    {R"q((`one;2 3;"456";(7;8 9)))q",
     "000004000000F56F6E6500070002000000020000000000000003000000000000000A0003000000343536000002000000"
     "F9070000000000000007000200000008000000000000000900000000000000"},
    {R"q((enlist 1h; 2; enlist 3j))q", "0000030000000500010000000100F902000000000000000700010000000300000000000000"},
    {R"q(`the`quick`brown`fox)q", "0B000400000074686500717569636B0062726F776E00666F7800"},
    {R"q(`jumps`over`a`lazy`dog)q", "0B00050000006A756D7073006F7665720061006C617A7900646F6700"},
    {R"q(``quick``fox)q", "0B000400000000717569636B0000666F7800"},
    {R"q(``)q", "0B00020000000000"},
    {R"q(("quick"; "brown"; "fox"; "jumps"; "over"; "a lazy"; "dog"))q",
     "0000070000000A0005000000717569636B0A000500000062726F776E0A0003000000666F780A00050000006A756D7073"
     "0A00040000006F7665720A000600000061206C617A790A0003000000646F67"},
    {R"q(("quick"; " "; "fox"; "jumps"; "over"; "a lazy"; "dog"))q",
     "0000070000000A0005000000717569636BF6200A0003000000666F780A00050000006A756D70730A00040000006F7665"
     "720A000600000061206C617A790A0003000000646F67"},
    {R"q(("one"; "two"; "3"))q", "0000030000000A00030000006F6E650A000300000074776FF633"},
    {R"q(("one"; "two"; enlist "3"))q", "0000030000000A00030000006F6E650A000300000074776F0A000100000033"},
    {R"q(2000.01.04D05:36:57.600 0Np)q", "0C000200000000C0CAFA20FE00000000000000000080"},
    {R"q((2001.01m; 0Nm))q", "0D00020000000C00000000000080"},
    {R"q(2001.01.01 2000.05.01 0Nd)q", "0E00030000006E0100007900000000000080"},
    {R"q(2000.01.04T05:36:57.600 0Nz)q", "0F0002000000AC1C5A643BDF0940000000000000F87F"},
    {R"q(0D05:36:57.600 0Nn)q", "10000200000000C0DD46631200000000000000000080"},
    {R"q(12:01 0Nu)q", "110002000000D102000000000080"},
    {R"q(12:05:00 0Nv)q", "120002000000ECA9000000000080"},
    {R"q(12:04:59.123 0Nt)q", "13000200000073BE970200000080"},
    {R"q(::)q", "6500"},
    {R"q({x+y})q", "64000A00050000007B782B797D"},
    {R"q({x+y}[3])q", "680200000064000A00050000007B782B797DF90300000000000000"},
    {R"q(insert [1])q", "6802000000661CF90100000000000000"},
    {R"q(xbar)q", "6471000A00240000006B297B782A792064697620783A245B3136683D6162735B40785D3B226A2224783B785D7D"},
    {R"q(not)q", "650F"},
    {R"q(and)q", "6605"},
    {R"q(md5)q", "68020000006610F9F1FFFFFFFFFFFFFF"},
    {R"q(any)q", "6902000000651C6802000000660BF662"},
    {R"q(save)q", "6A6471000A003C0000006B297B245B313D23703A605C3A2A7C605C3A783A2D3121783B7365745B783B2E202A705D3B20"
                  "20207820303A2E682E74785B7020315D402E2A705D7D"},
    {R"q(raze)q", "6B660C"},
    {R"q(sums)q", "6C6601"},
    {R"q(prev)q", "6D6600"},
    {R"q((enlist `a)!(enlist 1))q", "630B000100000061000700010000000100000000000000"},
    {R"q(1 2!`abc`cdefgh)q", "63070002000000010000000000000002000000000000000B00020000006162630063646566676800"},
    {R"q(`abc`def`gh!([] one: 1 2 3; two: 4 5 6))q",
     "630B000300000061626300646566006768006200630B00020000006F6E650074776F0000000200000007000300000001"
     "000000000000000200000000000000030000000000000007000300000004000000000000000500000000000000060000"
     "0000000000"},
    {R"q((`x`y!(`a;2)))q", "630B000200000078007900000002000000F56100F90200000000000000"},
    {R"q((1;2h;3.234;"4")!(`one;2 3;"456";(7;8 9)))q",
     "63000004000000F90100000000000000FB0200F7AC1C5A643BDF0940F634000004000000F56F6E650007000200000002"
     "0000000000000003000000000000000A0003000000343536000002000000F90700000000000000070002000000080000"
     "00000000000900000000000000"},
    {R"q((0 1; 2 3)!`first`second)q",
     "630000020000000700020000000000000000000000010000000000000007000200000002000000000000000300000000"
     "0000000B00020000006669727374007365636F6E6400"},
    {R"q(`A`B`C!((1;3.234;3);(`x`y!(`a;2));5.5e))q",
     "630B0003000000410042004300000003000000000003000000F90100000000000000F7AC1C5A643BDF0940F903000000"
     "00000000630B000200000078007900000002000000F56100F90200000000000000F80000B040"},
    {R"q(flip `abc`def!(1 2 3; 4 5 6))q",
     "6200630B0002000000616263006465660000000200000007000300000001000000000000000200000000000000030000"
     "0000000000070003000000040000000000000005000000000000000600000000000000"},
    {R"q(flip `name`iq!(`Dent`Beeblebrox`Prefect;98 42 126))q",
     "6200630B00020000006E616D65006971000000020000000B000300000044656E7400426565626C6562726F7800507265"
     "666563740007000300000062000000000000002A000000000000007E00000000000000"},
    {R"q(flip `name`iq`grade!(`Dent`Beeblebrox`Prefect;98 42 126;"a c"))q",
     "6200630B00030000006E616D65006971006772616465000000030000000B000300000044656E7400426565626C656272"
     "6F7800507265666563740007000300000062000000000000002A000000000000007E000000000000000A000300000061"
     "2063"},
    {R"q(flip `name`iq`fullname!(`Dent`Beeblebrox`Prefect;98 42 126;("Arthur Dent"; "Zaph)q"
     R"q(od Beeblebrox"; "Ford Prefect")))q",
     "6200630B00030000006E616D650069710066756C6C6E616D65000000030000000B000300000044656E7400426565626C"
     "6562726F7800507265666563740007000300000062000000000000002A000000000000007E0000000000000000000300"
     "00000A000B0000004172746875722044656E740A00110000005A6170686F6420426565626C6562726F780A000C000000"
     "466F72642050726566656374"},
    {R"q(flip `name`iq`fullname!(`Dent`Beeblebrox`Prefect;98 42 126;("Arthur Dent"; " "; )q"
     R"q("Ford Prefect")))q",
     "6200630B00030000006E616D650069710066756C6C6E616D65000000030000000B000300000044656E7400426565626C"
     "6562726F7800507265666563740007000300000062000000000000002A000000000000007E0000000000000000000300"
     "00000A000B0000004172746875722044656E74F6200A000C000000466F72642050726566656374"},
    {R"q(flip `name`iq`misc!(`Dent`Beeblebrox`Prefect;98 42 126;("The Hitch Hiker's Guide)q"
     R"q( to the Galaxy"; 160; 1979.10.12)))q",
     "6200630B00030000006E616D65006971006D697363000000030000000B000300000044656E7400426565626C6562726F"
     "7800507265666563740007000300000062000000000000002A000000000000007E000000000000000000030000000A00"
     "250000005468652048697463682048696B6572277320477569646520746F207468652047616C617879F9A00000000000"
     "0000F226E3FFFF"},
    {R"q(([] sc:1 2 3; nsc:(1 2; 3 4; 5 6 7)))q",
     "6200630B00020000007363006E7363000000020000000700030000000100000000000000020000000000000003000000"
     "000000000000030000000700020000000100000000000000020000000000000007000200000003000000000000000400"
     "000000000000070003000000050000000000000006000000000000000700000000000000"},
    {R"q(([] sc:1 2 3; nsc:(1 2; 3 4; 5 6)))q",
     "6200630B00020000007363006E7363000000020000000700030000000100000000000000020000000000000003000000"
     "000000000000030000000700020000000100000000000000020000000000000007000200000003000000000000000400"
     "00000000000007000200000005000000000000000600000000000000"},
    {R"q(([] name:`symbol$(); iq:`int$()))q", "6200630B00020000006E616D65006971000000020000000B0000000000060000000000"},
    {R"q(([] pos:`d1`d2`d3;dates:(2001.01.01;2000.05.01;0Nd)))q",
     "6200630B0002000000706F73006461746573000000020000000B00030000006431006432006433000E00030000006E01"
     "00007900000000000080"},
    {R"q(([eid:1001 1002 1003] pos:`d1`d2`d3;dates:(2001.01.01;2000.05.01;0Nd)))q",
     "636200630B000100000065696400000001000000070003000000E903000000000000EA03000000000000EB0300000000"
     "00006200630B0002000000706F73006461746573000000020000000B00030000006431006432006433000E0003000000"
     "6E0100007900000000000080"},
    {R"q(([k: 1 2 3] v: `a`b`c))q",
     "636200630B00010000006B00000001000000070003000000010000000000000002000000000000000300000000000000"
     "6200630B000100000076000000010000000B0003000000610062006300"},
    {R"q(0Ng)q", "FE00000000000000000000000000000000"},
    {R"q("G"$"8c680a01-5a49-5aab-5a65-d4bfddb6a661")q", "FE8C680A015A495AAB5A65D4BFDDB6A661"},
    {R"q("G"$"00000000-0000-0000-0000-000000000000")q", "FE00000000000000000000000000000000"},
    {R"q(("G"$"8c680a01-5a49-5aab-5a65-d4bfddb6a661"; 0Ng))q",
     "0200020000008C680A015A495AAB5A65D4BFDDB6A66100000000000000000000000000000000"},
    {R"q(1#([] sym:`x`x`x;str:"  a"))q",
     "6200630B000200000073796D00737472000000020000000B000100000078000A000100000020"},
    {R"q(-1#([] sym:`x`x`x;str:"  a"))q",
     "6200630B000200000073796D00737472000000020000000B000100000078000A000100000061"},
    {R"q(2#([] sym:`x`x`x`x;str:"  aa"))q",
     "6200630B000200000073796D00737472000000020000000B0002000000780078000A00020000002020"},
    {R"q(-2#([] sym:`x`x`x`x;str:"  aa"))q",
     "6200630B000200000073796D00737472000000020000000B0002000000780078000A00020000006161"},
};

const Example Compressed[] = {
    {R"q(1000#`q)q", "DE070000800B00E80300007171FFAA7171FF7171FF7171FF7171FF2A7171FF7171FF7171BF"},
    {R"q(([] q:1000#`q))q",
     "EF070000006200630B0001000034007100000001020B00E803570000710071FF0071FF0071FF005571FF0071FF0071FF"
     "0071FF000171BE"},
    {R"q(([] a:til 200;b:25+til 200;c:200#`a))q",
     "3F0E0000006200630B00030000580061006201000000030207AC00C800010006010005020005DB030200020400020001"
     "0500010002BE0600020001070000010001080001ED000209000200010A000100020B00DB000200000C000000030D0003"
     "0000B60E000000030F000300001000006D00031100030000120000000313DB0003000014000000031500030000B61600"
     "00000317000300001800006D000319000300001A000000031BDB000300001C000000031D00030000B61E000000031F00"
     "0300002000006D00032100030000220000000323DB0003000024000000032500030000B6260000000327000300002800"
     "006D000329000300002A000000032BDB000300002C000000032D00030000B62E000000032F000300003000006D000331"
     "00030000320000000333DB0003000034000000033500030000B6360000000337000300003800006D000339000300003A"
     "000000033BDB000300003C000000033D00030000B63E000000033F000300004000006D00034100030000420000000343"
     "DB0003000044000000034500030000B6460000000347000300004800006D000349000300004A000000034BDB00030000"
     "4C000000034D00030000B64E000000034F000300005000006D00035100030000520000000353DB000300005400000003"
     "5500030000B6560000000357000300005800006D000359000300005A000000035BDB000300005C000000035D00030000"
     "B65E000000035F00030000600000B7000361000003006200000463000454006400056500056600056755000568000569"
     "00056A00056B5500056C00056D00056E00056F5500057000057100057200057355000574000575000576000577550005"
     "7800057900057A00057B5500057C00057D00057E00057F55000580000581000582000583550005840005850005860005"
     "875500058800058900058A00058B5500058C00058D00058E00058F550005900005910005920005935500059400059500"
     "05960005975500059800059900059A00059B5500059C00059D00059E00059F550005A00005A10005A20005A3550005A4"
     "0005A50005A60005A7550005A80005A90005AA0005AB550005AC0005AD0005AE0005AF550005B00005B10005B20005B3"
     "550005B40005B50005B60005B7550005B80005B90005BA0005BB550005BC0005BD0005BE0005BF550005C00005C10005"
     "C20005C3550005C40005C50005C60005C7FF00050700C80219FF00053AFF00055BFFFF00057CFF00059DFF0005BE4EC8"
     "020002B6C900020001CA00010002CB00026D0001CC00010002CD00020001CEDB00010002CF00020001D000010002B6D1"
     "00020001D200010002D300026D0001D400010002D500020001D6DB00010002D700020001D800010002B6D900020001DA"
     "00010002DB00026D0001DC00010002DD00020001DEDB00010002DF00020001E0000100022F0B00C802610061FF00618A"},
};

std::string unhex(std::string_view hex) {
  std::string bytes;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    bytes.push_back(char(std::stoi(std::string(hex.substr(i, 2)), nullptr, 16)));
  }
  return bytes;
}

std::string hexOf(std::string_view bytes) {
  static constexpr char Digits[] = "0123456789ABCDEF";
  std::string hex;
  for (const char c : bytes) {
    hex.push_back(Digits[uint8_t(c) >> 4]);
    hex.push_back(Digits[uint8_t(c) & 15]);
  }
  return hex;
}

std::span<const std::byte> bytesOf(const std::string &bytes) { return std::as_bytes(std::span(bytes)); }

/// The object of an example, as bytes
std::string object(std::string_view expression) {
  static const std::map<std::string_view, std::string_view> examples = [] {
    std::map<std::string_view, std::string_view> map;
    for (const Example &example : Examples) {
      map.emplace(example.expression, example.hex);
    }
    return map;
  }();
  const auto found = examples.find(expression);
  if (found == examples.end()) {
    throw std::invalid_argument("no example " + std::string(expression));
  }
  return unhex(found->second);
}

/// A message of object: its header, then it
std::string message(std::string_view object, MessageType type = MessageType::Response, bool compressed = false) {
  std::string bytes{char(1), char(type), char(compressed), char(0), 0, 0, 0, 0};
  bytes += object;
  const auto size = uint32_t(bytes.size());
  std::memcpy(bytes.data() + 4, &size, 4);
  return bytes;
}

/// The bytes of the objects that write writes, without the header of their message
std::string written(const std::function<void(Writer &)> &write) {
  std::string out;
  Writer writer(out);
  writer.begin(MessageType::Async);
  write(writer);
  writer.end();
  return out.substr(HeaderSize);
}

/// What readMessage() throws for a message of object
std::string readError(std::string_view object) {
  const std::string bytes = message(object);
  try {
    readMessage(bytesOf(bytes));
  } catch (const std::runtime_error &e) {
    return e.what();
  }
  return "";
}

std::vector<std::string> symbolsOf(const Object &object) {
  std::vector<std::string> symbols;
  for (const std::string_view symbol : object.symbols()) {
    symbols.emplace_back(symbol);
  }
  return symbols;
}

template <class T> std::vector<T> itemsOf(const Object &object) {
  std::vector<T> items;
  for (uint32_t i = 0; i < object.size(); ++i) {
    items.push_back(object.at<T>(i));
  }
  return items;
}

constexpr int64_t NullLong = std::numeric_limits<int64_t>::min();
constexpr int32_t NullInt = std::numeric_limits<int32_t>::min();

/// The 3 objects of compressed examples, written
std::string thousandQs(Writer &writer) {
  writer.symbols(1000);
  for (int i = 0; i < 1000; ++i) {
    writer.symbolItem("q");
  }
  return "1000#`q";
}

void writeExpanded(Writer &writer, std::string_view expression) {
  if (expression == "1000#`q") {
    thousandQs(writer);
  } else if (expression == "([] q:1000#`q)") {
    writer.table();
    writer.symbols(1);
    writer.symbolItem("q");
    writer.list(1);
    thousandQs(writer);
  } else {
    ASSERT_EQ(expression, "([] a:til 200;b:25+til 200;c:200#`a)");
    writer.table();
    writer.symbols(3);
    for (const char *name : {"a", "b", "c"}) {
      writer.symbolItem(name);
    }
    writer.list(3);
    for (const int64_t start : {0, 25}) {
      std::byte *items = writer.vector(Type::Long, 200);
      for (int64_t i = 0; i < 200; ++i) {
        const int64_t value = start + i;
        std::memcpy(items + i * 8, &value, 8);
      }
    }
    writer.symbols(200);
    for (int i = 0; i < 200; ++i) {
      writer.symbolItem("a");
    }
  }
}

} // namespace

// Every example reads, as one object of the whole message, of the type of its first byte
TEST(KdbIpc, ReadsEveryExample) {
  for (const Example &example : Examples) {
    SCOPED_TRACE(example.expression);
    const std::string bytes = message(unhex(example.hex));
    const Object read = readMessage(bytesOf(bytes));
    EXPECT_EQ(read.bytes().data(), bytesOf(bytes).data() + HeaderSize);
    EXPECT_EQ(read.bytes().size(), bytes.size() - HeaderSize);
    const auto type = int8_t(bytes[HeaderSize]);
    EXPECT_EQ(read.isAtom(), type < 0 && type != -128);
    EXPECT_EQ(int(read.type()), read.isAtom() ? -type : type);
  }
}

TEST(KdbIpc, Atoms) {
  const auto atom = [](std::string_view expression, Type type) {
    static std::list<std::string> messages; // the objects are views into them
    messages.push_back(message(object(expression)));
    const Object read = readMessage(bytesOf(messages.back()));
    EXPECT_EQ(read.type(), type) << expression;
    EXPECT_TRUE(read.isAtom()) << expression;
    EXPECT_EQ(read.size(), 1u) << expression;
    return read;
  };
  EXPECT_EQ(atom("1", Type::Long).at<int64_t>(0), 1);
  EXPECT_EQ(atom("89421099511627575j", Type::Long).at<int64_t>(0), 89421099511627575);
  EXPECT_EQ(atom("1i", Type::Int).at<int32_t>(0), 1);
  EXPECT_EQ(atom("-234h", Type::Short).at<int16_t>(0), -234);
  EXPECT_EQ(atom("0b", Type::Boolean).at<uint8_t>(0), 0);
  EXPECT_EQ(atom("1b", Type::Boolean).at<uint8_t>(0), 1);
  EXPECT_EQ(atom("0x2a", Type::Byte).at<uint8_t>(0), 0x2a);
  EXPECT_EQ(atom("3.234", Type::Float).at<double>(0), 3.234);
  EXPECT_EQ(atom("5.5e", Type::Real).at<float>(0), 5.5f);
  EXPECT_EQ(atom(R"("0")", Type::Char).text(), "0");
  EXPECT_EQ(atom("`abc", Type::Symbol).text(), "abc");
  EXPECT_EQ(atom("`", Type::Symbol).text(), "");
  EXPECT_EQ(atom("2000.01.04D05:36:57.600", Type::Timestamp).at<int64_t>(0), 279417600000000);
  EXPECT_EQ(atom("2001.01m", Type::Month).at<int32_t>(0), 12);
  EXPECT_EQ(atom("2001.01.01", Type::Date).at<int32_t>(0), 366);
  EXPECT_EQ(atom("2000.01.04T05:36:57.600", Type::Datetime).at<double>(0), 3.234);
  EXPECT_EQ(atom("0D05:36:57.600", Type::Timespan).at<int64_t>(0), 20217600000000);
  EXPECT_EQ(atom("12:01", Type::Minute).at<int32_t>(0), 721);
  EXPECT_EQ(atom("12:05:00", Type::Second).at<int32_t>(0), 43500);
  EXPECT_EQ(atom("12:04:59.123", Type::Time).at<int32_t>(0), 43499123);
  EXPECT_EQ(atom("0Nh", Type::Short).at<int16_t>(0), std::numeric_limits<int16_t>::min());
  EXPECT_EQ(atom("0Ni", Type::Int).at<int32_t>(0), NullInt);
  EXPECT_EQ(atom("0Nj", Type::Long).at<int64_t>(0), NullLong);
  EXPECT_EQ(atom("0Np", Type::Timestamp).at<int64_t>(0), NullLong);
  EXPECT_EQ(atom("0Nd", Type::Date).at<int32_t>(0), NullInt);
  EXPECT_TRUE(std::isnan(atom("0Ne", Type::Real).at<float>(0)));
  EXPECT_TRUE(std::isnan(atom("0n", Type::Float).at<double>(0)));
  const auto guid = atom(R"("G"$"8c680a01-5a49-5aab-5a65-d4bfddb6a661")", Type::Guid).at<std::array<uint8_t, 16>>(0);
  EXPECT_EQ(hexOf({reinterpret_cast<const char *>(guid.data()), 16}), "8C680A015A495AAB5A65D4BFDDB6A661");

  const std::string error = message(object("1+`"));
  const Object read = readMessage(bytesOf(error));
  EXPECT_EQ(read.type(), Type::Error);
  EXPECT_FALSE(read.isAtom());
  EXPECT_EQ(read.text(), "type");
}

TEST(KdbIpc, Vectors) {
  const std::string longs = message(object("1 0N 3"));
  Object read = readMessage(bytesOf(longs));
  EXPECT_EQ(read.type(), Type::Long);
  EXPECT_FALSE(read.isAtom());
  EXPECT_EQ(read.attribute(), Attribute::None);
  EXPECT_EQ(itemsOf<int64_t>(read), (std::vector<int64_t>{1, NullLong, 3}));
  EXPECT_EQ(read.data(), read.bytes().data() + 6);
  EXPECT_EQ(read.objects().size(), 0u);
  EXPECT_EQ(read.text(), "");

  const std::string shorts = message(object("(1h;0Nh;3h)"));
  EXPECT_EQ(itemsOf<int16_t>(readMessage(bytesOf(shorts))), (std::vector<int16_t>{1, -32768, 3}));
  const std::string floats = message(object("3.23 6.46"));
  EXPECT_EQ(itemsOf<double>(readMessage(bytesOf(floats))), (std::vector<double>{3.23, 6.46}));
  const std::string chars = message(object(R"("quick brown fox jumps over a lazy dog")"));
  EXPECT_EQ(readMessage(bytesOf(chars)).text(), "quick brown fox jumps over a lazy dog");
  const std::string empty = message(object(R"("")"));
  EXPECT_EQ(readMessage(bytesOf(empty)).size(), 0u);
  EXPECT_EQ(readMessage(bytesOf(empty)).text(), "");
  const std::string times = message(object("2000.01.04D05:36:57.600 0Np"));
  read = readMessage(bytesOf(times));
  EXPECT_EQ(read.type(), Type::Timestamp);
  EXPECT_EQ(itemsOf<int64_t>(read), (std::vector<int64_t>{279417600000000, NullLong}));
  const std::string guids = message(object(R"(("G"$"8c680a01-5a49-5aab-5a65-d4bfddb6a661"; 0Ng))"));
  read = readMessage(bytesOf(guids));
  EXPECT_EQ(read.type(), Type::Guid);
  EXPECT_EQ(read.size(), 2u);
  using Guid = std::array<uint8_t, 16>;
  EXPECT_EQ(read.at<Guid>(1), Guid{});

  const std::string symbols = message(object("`the`quick`brown`fox"));
  read = readMessage(bytesOf(symbols));
  EXPECT_EQ(read.type(), Type::Symbol);
  EXPECT_EQ(read.size(), 4u);
  EXPECT_EQ(read.symbols().size(), 4u);
  EXPECT_EQ(symbolsOf(read), (std::vector<std::string>{"the", "quick", "brown", "fox"}));
  EXPECT_EQ(read.text(), "");
  const std::string nulls = message(object("``quick``fox"));
  EXPECT_EQ(symbolsOf(readMessage(bytesOf(nulls))), (std::vector<std::string>{"", "quick", "", "fox"}));
  const std::string none = message(object("``"));
  EXPECT_EQ(symbolsOf(readMessage(bytesOf(none))), (std::vector<std::string>{"", ""}));

  const std::string sorted = message(unhex("070103000000"
                                           "0000000000000000"
                                           "0100000000000000"
                                           "0200000000000000"));
  EXPECT_EQ(readMessage(bytesOf(sorted)).attribute(), Attribute::Sorted);
}

// The end of a symbol vector is found 8 bytes at a time: its last '\0' anywhere in a word, followed by bytes that
// aren't 0; bytes 0x80 in its symbols (UTF-8), which are not ends
TEST(KdbIpc, SymbolEnds) {
  const auto check = [](const std::vector<std::string> &symbols, const std::string &after) {
    const std::string bytes = message(written([&](Writer &w) {
      w.list(2);
      w.symbols(uint32_t(symbols.size()));
      for (const std::string &symbol : symbols) {
        w.symbolItem(symbol);
      }
      w.symbol(after);
    }));
    const Object read = readMessage(bytesOf(bytes));
    EXPECT_EQ(symbolsOf(read.objects()[0]), symbols);
    EXPECT_EQ(read.objects()[1].text(), after);
  };
  for (size_t size = 0; size < 12; ++size) {
    SCOPED_TRACE(size);
    check({std::string(size, 'a')}, "xyzwvuts");
    check({"b", std::string(size, 'a')}, "xyzwvuts");
  }
  check({"\xC3\x80x", "abcdef", "g", "h"}, "end");                          // A grave
  check({"\xE2\x82\xAC", "\x80\x80\x80\x80\x80\x80\x80\x80", "c"}, "\x80"); // the euro sign
}

TEST(KdbIpc, Lists) {
  const std::string mixed = message(object("(1;`bcd;\"0bc\";5.5e)"));
  Object read = readMessage(bytesOf(mixed));
  EXPECT_EQ(read.type(), Type::List);
  EXPECT_EQ(read.size(), 4u);
  ASSERT_EQ(read.objects().size(), 4u);
  std::vector<Type> types;
  for (const Object &item : read.objects()) {
    types.push_back(item.type());
  }
  EXPECT_EQ(types, (std::vector<Type>{Type::Long, Type::Symbol, Type::Char, Type::Real}));
  EXPECT_EQ(read.objects()[0].at<int64_t>(0), 1);
  EXPECT_EQ(read.objects()[1].text(), "bcd");
  EXPECT_EQ(read.objects()[2].text(), "0bc");
  EXPECT_FALSE(read.objects()[2].isAtom());
  EXPECT_EQ(read.objects()[3].at<float>(0), 5.5f);
  auto it = read.objects().begin();
  EXPECT_EQ((it++)->type(), Type::Long);
  EXPECT_EQ(it->type(), Type::Symbol);

  const std::string nested = message(object("(`one;2 3;\"456\";(7;8 9))"));
  read = readMessage(bytesOf(nested));
  EXPECT_EQ(itemsOf<int64_t>(read.objects()[3].objects()[1]), (std::vector<int64_t>{8, 9}));
  EXPECT_EQ(read.objects()[3].objects()[0].at<int64_t>(0), 7);

  const std::string none = message(object("()"));
  read = readMessage(bytesOf(none));
  EXPECT_EQ(read.type(), Type::List);
  EXPECT_EQ(read.size(), 0u);
  EXPECT_EQ(read.objects().begin(), read.objects().end());

  const std::string withNull = message(object("(42;::;`foo)"));
  read = readMessage(bytesOf(withNull));
  EXPECT_EQ(read.objects()[1].type(), Type::Unary);
  EXPECT_EQ(read.objects()[1].at<uint8_t>(0), 0);
  EXPECT_EQ(read.objects()[2].text(), "foo");
}

TEST(KdbIpc, Dicts) {
  const std::string bytes = message(object("1 2!`abc`cdefgh"));
  Object read = readMessage(bytesOf(bytes));
  EXPECT_EQ(read.type(), Type::Dict);
  EXPECT_EQ(read.size(), 2u);
  EXPECT_EQ(read.objects().size(), 2u);
  EXPECT_EQ(itemsOf<int64_t>(read.keys()), (std::vector<int64_t>{1, 2}));
  EXPECT_EQ(symbolsOf(read.values()), (std::vector<std::string>{"abc", "cdefgh"}));
  EXPECT_EQ(read.values().bytes().data() + read.values().bytes().size(), read.bytes().data() + read.bytes().size());

  const std::string ofTable = message(object("`abc`def`gh!([] one: 1 2 3; two: 4 5 6)"));
  read = readMessage(bytesOf(ofTable));
  EXPECT_EQ(read.size(), 3u);
  EXPECT_EQ(read.values().type(), Type::Table);
  EXPECT_EQ(read.values().size(), 3u);
  EXPECT_EQ(itemsOf<int64_t>(read.values().values().objects()[1]), (std::vector<int64_t>{4, 5, 6}));

  const std::string ofAtom = message(object("(`x`y!(`a;2))"));
  read = readMessage(bytesOf(ofAtom));
  EXPECT_EQ(read.values().objects()[1].at<int64_t>(0), 2);

  const std::string sorted = message("\x7F" + object("1 2!`abc`cdefgh").substr(1));
  read = readMessage(bytesOf(sorted));
  EXPECT_EQ(read.type(), Type::SortedDict);
  EXPECT_EQ(symbolsOf(read.values()), (std::vector<std::string>{"abc", "cdefgh"}));
}

TEST(KdbIpc, Tables) {
  const std::string bytes = message(object(R"(flip `name`iq`grade!(`Dent`Beeblebrox`Prefect;98 42 126;"a c"))"));
  Object read = readMessage(bytesOf(bytes));
  EXPECT_EQ(read.type(), Type::Table);
  EXPECT_EQ(read.size(), 3u);
  EXPECT_EQ(read.objects().size(), 1u);
  EXPECT_EQ(read.objects()[0].type(), Type::Dict);
  EXPECT_EQ(symbolsOf(read.keys()), (std::vector<std::string>{"name", "iq", "grade"}));
  const Object columns = read.values();
  EXPECT_EQ(columns.type(), Type::List);
  ASSERT_EQ(columns.size(), 3u);
  EXPECT_EQ(symbolsOf(columns.objects()[0]), (std::vector<std::string>{"Dent", "Beeblebrox", "Prefect"}));
  EXPECT_EQ(itemsOf<int64_t>(columns.objects()[1]), (std::vector<int64_t>{98, 42, 126}));
  EXPECT_EQ(columns.objects()[2].text(), "a c");

  const std::string listColumn = message(object("([] sc:1 2 3; nsc:(1 2; 3 4; 5 6 7))"));
  read = readMessage(bytesOf(listColumn));
  EXPECT_EQ(read.size(), 3u);
  EXPECT_EQ(itemsOf<int64_t>(read.values().objects()[1].objects()[2]), (std::vector<int64_t>{5, 6, 7}));

  const std::string empty = message(object("([] name:`symbol$(); iq:`int$())"));
  read = readMessage(bytesOf(empty));
  EXPECT_EQ(read.size(), 0u);
  EXPECT_EQ(read.values().objects()[1].type(), Type::Int);

  const std::string keyed = message(object("([k: 1 2 3] v: `a`b`c)"));
  read = readMessage(bytesOf(keyed));
  EXPECT_EQ(read.type(), Type::Dict);
  EXPECT_EQ(read.size(), 3u);
  EXPECT_EQ(read.keys().type(), Type::Table);
  EXPECT_EQ(itemsOf<int64_t>(read.keys().values().objects()[0]), (std::vector<int64_t>{1, 2, 3}));
  EXPECT_EQ(symbolsOf(read.values().keys()), (std::vector<std::string>{"v"}));
  EXPECT_EQ(read.values().size(), 3u);
  EXPECT_EQ(symbolsOf(read.values().values().objects()[0]), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(KdbIpc, Functions) {
  const auto read = [](std::string_view expression) {
    static std::list<std::string> messages;
    messages.push_back(message(object(expression)));
    return readMessage(bytesOf(messages.back()));
  };
  EXPECT_EQ(read("{x+y}").type(), Type::Lambda);
  EXPECT_EQ(read("{x+y}").text(), "{x+y}");
  EXPECT_EQ(read("xbar").text().substr(0, 3), "k){");
  const Object projection = read("{x+y}[3]");
  EXPECT_EQ(projection.type(), Type::Projection);
  EXPECT_EQ(projection.size(), 2u);
  EXPECT_EQ(projection.objects()[0].text(), "{x+y}");
  EXPECT_EQ(projection.objects()[1].at<int64_t>(0), 3);
  EXPECT_EQ(read("not").type(), Type::Unary);
  EXPECT_EQ(read("not").at<uint8_t>(0), 0x0f);
  EXPECT_EQ(read("and").type(), Type::Binary);
  EXPECT_EQ(read("and").at<uint8_t>(0), 5);
  EXPECT_EQ(read("any").type(), Type::Composition);
  EXPECT_EQ(read("any").objects()[1].type(), Type::Projection);
  EXPECT_EQ(read("save").type(), Type::Each);
  EXPECT_EQ(read("save").objects()[0].type(), Type::Lambda);
  EXPECT_EQ(read("raze").type(), Type::Over);
  EXPECT_EQ(read("raze").objects()[0].at<uint8_t>(0), 0x0c);
  EXPECT_EQ(read("sums").type(), Type::Scan);
  EXPECT_EQ(read("prev").type(), Type::EachPrior);
  for (const auto &[byte, type] : {std::pair{'\x6E', Type::EachRight}, std::pair{'\x6F', Type::EachLeft}}) {
    const std::string bytes = message(std::string{byte, '\x66', '\x00'});
    EXPECT_EQ(readMessage(bytesOf(bytes)).type(), type);
    EXPECT_EQ(readMessage(bytesOf(bytes)).objects()[0].type(), Type::Binary);
  }
  const std::string ternary = message("\x67\x01");
  EXPECT_EQ(readMessage(bytesOf(ternary)).type(), Type::Ternary);
}

// The writer gives the bytes of q
TEST(KdbIpc, WritesAsQ) {
  const auto expect = [](std::string_view expression, const std::function<void(Writer &)> &write) {
    EXPECT_EQ(hexOf(written(write)), hexOf(object(expression))) << expression;
  };
  expect("1", [](Writer &w) { w.atom(Type::Long, int64_t(1)); });
  expect("1i", [](Writer &w) { w.atom(Type::Int, int32_t(1)); });
  expect("-234h", [](Writer &w) { w.atom(Type::Short, int16_t(-234)); });
  expect("1b", [](Writer &w) { w.atom(Type::Boolean, true); });
  expect("0x2a", [](Writer &w) { w.atom(Type::Byte, uint8_t(0x2a)); });
  expect("3.234", [](Writer &w) { w.atom(Type::Float, 3.234); });
  expect("5.5e", [](Writer &w) { w.atom(Type::Real, 5.5f); });
  expect(R"("0")", [](Writer &w) { w.atom(Type::Char, '0'); });
  expect("2000.01.04D05:36:57.600", [](Writer &w) { w.atom(Type::Timestamp, int64_t(279417600000000)); });
  expect("2001.01m", [](Writer &w) { w.atom(Type::Month, int32_t(12)); });
  expect("2001.01.01", [](Writer &w) { w.atom(Type::Date, int32_t(366)); });
  expect("2000.01.04T05:36:57.600", [](Writer &w) { w.atom(Type::Datetime, 3.234); });
  expect("0D05:36:57.600", [](Writer &w) { w.atom(Type::Timespan, int64_t(20217600000000)); });
  expect("12:01", [](Writer &w) { w.atom(Type::Minute, int32_t(721)); });
  expect("12:05:00", [](Writer &w) { w.atom(Type::Second, int32_t(43500)); });
  expect("12:04:59.123", [](Writer &w) { w.atom(Type::Time, int32_t(43499123)); });
  expect("0Nh", [](Writer &w) { w.atom(Type::Short, std::numeric_limits<int16_t>::min()); });
  expect("0Nj", [](Writer &w) { w.atom(Type::Long, NullLong); });
  expect("0Ne", [](Writer &w) { w.atom(Type::Real, std::numeric_limits<float>::quiet_NaN()); });
  expect("0n", [](Writer &w) { w.atom(Type::Float, std::numeric_limits<double>::quiet_NaN()); });
  expect(R"("G"$"8c680a01-5a49-5aab-5a65-d4bfddb6a661")", [](Writer &w) {
    std::array<char, 16> guid;
    std::memcpy(guid.data(), unhex("8C680A015A495AAB5A65D4BFDDB6A661").data(), 16);
    w.atom(Type::Guid, guid);
  });
  expect("`abc", [](Writer &w) { w.symbol("abc"); });
  expect("`", [](Writer &w) { w.symbol(""); });
  expect(R"("abc")", [](Writer &w) { w.chars("abc"); });
  expect(R"("")", [](Writer &w) { w.chars(""); });
  expect("1+`", [](Writer &w) { w.error("type"); });

  expect("(0b;1b;0b)", [](Writer &w) { std::memcpy(w.vector(Type::Boolean, 3), "\0\1\0", 3); });
  expect("1 2 3", [](Writer &w) {
    std::byte *items = w.vector(Type::Long, 3);
    for (int64_t i = 0; i < 3; ++i) {
      const int64_t value = i + 1;
      std::memcpy(items + 8 * i, &value, 8);
    }
  });
  expect("(5.5e; 0Ne)", [](Writer &w) {
    const float values[] = {5.5f, std::numeric_limits<float>::quiet_NaN()};
    std::memcpy(w.vector(Type::Real, 2), values, sizeof values);
  });
  expect("2000.01.04D05:36:57.600 0Np", [](Writer &w) {
    const int64_t values[] = {279417600000000, NullLong};
    std::memcpy(w.vector(Type::Timestamp, 2), values, sizeof values);
  });
  expect("`the`quick`brown`fox", [](Writer &w) {
    w.symbols(4);
    for (const char *symbol : {"the", "quick", "brown", "fox"}) {
      w.symbolItem(symbol);
    }
  });
  expect("``", [](Writer &w) {
    w.symbols(2);
    w.symbolItem("");
    w.symbolItem("");
  });
  expect("()", [](Writer &w) { w.list(0); });
  expect("(1;`bcd;\"0bc\";5.5e)", [](Writer &w) {
    w.list(4);
    w.atom(Type::Long, int64_t(1));
    w.symbol("bcd");
    w.chars("0bc");
    w.atom(Type::Real, 5.5f);
  });
  expect("1 2!`abc`cdefgh", [](Writer &w) {
    w.dict();
    const int64_t keys[] = {1, 2};
    std::memcpy(w.vector(Type::Long, 2), keys, sizeof keys);
    w.symbols(2);
    w.symbolItem("abc");
    w.symbolItem("cdefgh");
  });
  expect("flip `name`iq!(`Dent`Beeblebrox`Prefect;98 42 126)", [](Writer &w) {
    w.table();
    w.symbols(2);
    w.symbolItem("name");
    w.symbolItem("iq");
    w.list(2);
    w.symbols(3);
    for (const char *name : {"Dent", "Beeblebrox", "Prefect"}) {
      w.symbolItem(name);
    }
    const int64_t iqs[] = {98, 42, 126};
    std::memcpy(w.vector(Type::Long, 3), iqs, sizeof iqs);
  });
  expect("([k: 1 2 3] v: `a`b`c)", [](Writer &w) {
    w.dict();
    w.table();
    w.symbols(1);
    w.symbolItem("k");
    w.list(1);
    const int64_t keys[] = {1, 2, 3};
    std::memcpy(w.vector(Type::Long, 3), keys, sizeof keys);
    w.table();
    w.symbols(1);
    w.symbolItem("v");
    w.list(1);
    w.symbols(3);
    for (const char *value : {"a", "b", "c"}) {
      w.symbolItem(value);
    }
  });
}

// Headers, several messages in one string, attributes, symbols cut at a '\0', and what the writer refuses
TEST(KdbIpc, Writer) {
  std::string out = "x";
  Writer writer(out);
  writer.begin(MessageType::Sync);
  writer.symbol(std::string_view("ab\0cd", 5));
  writer.end();
  writer.begin(MessageType::Async);
  writer.symbols(1, Attribute::Unique);
  writer.symbolItem(std::string_view("e\0f", 3));
  writer.end();
  writer.begin(MessageType::Response);
  writer.error(std::string_view("no\0", 3));
  writer.end();
  EXPECT_EQ(hexOf(out), "78"                       // x
                        "010100000C000000F5616200" // `ab
                        "01000000100000000B02010000006500"
                        "010200000C000000806E6F00");
  writer.begin(MessageType::Async);
  std::byte *sorted = writer.vector(Type::Int, 2, Attribute::Sorted);
  sorted[0] = std::byte{7};
  writer.end();
  EXPECT_EQ(sorted, reinterpret_cast<std::byte *>(out.data()) + out.size() - 8);
  EXPECT_EQ(hexOf(out.substr(out.size() - 22)), "0100000016000000"
                                                "060102000000"
                                                "0700000000000000");

  // a small message in a large string grows it by little; the items of a vector are zeros, though written before
  std::string reused;
  reused.reserve(1 << 20);
  Writer small(reused);
  small.begin(MessageType::Async);
  std::memset(small.vector(Type::Long, 4), 0xFF, 32);
  EXPECT_LE(reused.size(), 256u);
  small.end();
  EXPECT_EQ(reused.size(), 46u);
  reused.clear();
  Writer again(reused);
  again.begin(MessageType::Async);
  const std::byte *items = again.vector(Type::Long, 4);
  EXPECT_EQ(std::count(items, items + 32, std::byte{0}), 32);
  again.end();

  EXPECT_THROW(writer.atom(Type::Long, int32_t(1)), std::logic_error);
  EXPECT_THROW(writer.atom(Type::Symbol, 'x'), std::logic_error);
  EXPECT_THROW(writer.atom(Type::List, 'x'), std::logic_error);
  EXPECT_THROW(writer.vector(Type::Symbol, 1), std::logic_error);
  EXPECT_THROW(writer.vector(Type::List, 1), std::logic_error);
  EXPECT_THROW(writer.list(uint32_t(1) << 31), std::length_error);
  EXPECT_THROW(writer.symbols(uint32_t(1) << 31), std::length_error);
}

// The compressed examples expand to the objects written, and those compress to the bytes of q
TEST(KdbIpc, CompressesAsQ) {
  for (const Example &example : Compressed) {
    SCOPED_TRACE(example.expression);
    std::string plain;
    Writer writer(plain);
    writer.begin(MessageType::Async);
    writeExpanded(writer, example.expression);
    writer.end();
    std::string compressed;
    ASSERT_TRUE(compress(bytesOf(plain), compressed));
    EXPECT_EQ(hexOf(compressed.substr(HeaderSize)), example.hex);
    EXPECT_EQ(hexOf(compressed.substr(0, 4)), "01000100");
    EXPECT_EQ(readHeader(bytesOf(compressed)).size, compressed.size());
    EXPECT_TRUE(readHeader(bytesOf(compressed)).compressed);

    const std::string fromQ = message(unhex(example.hex), MessageType::Async, true);
    std::string expanded = "reused";
    uncompress(bytesOf(fromQ), expanded, plain.size());
    EXPECT_EQ(hexOf(expanded), hexOf(plain));
    EXPECT_EQ(readMessage(bytesOf(expanded)).bytes().size(), plain.size() - HeaderSize);
  }
}

// The last 2 bytes are never copied, as in q: "xy" at the end is written as it is, though "xy" came before
TEST(KdbIpc, CompressesTheEndAsQ) {
  std::string text;
  for (int i = 0; i < 1500; ++i) {
    text += "xy";
  }
  const std::string plain = message(written([&](Writer &w) { w.chars(text + "zxy"); }), MessageType::Async);
  std::string compressed;
  ASSERT_TRUE(compress(bytesOf(plain), compressed));
  EXPECT_EQ(compressed.substr(compressed.size() - 2), "xy");
  std::string expanded;
  uncompress(bytesOf(compressed), expanded, plain.size());
  EXPECT_TRUE(expanded == plain);
  // without its last byte, written as it is
  std::string cut = compressed.substr(0, compressed.size() - 1);
  const auto size = uint32_t(cut.size());
  std::memcpy(cut.data() + 4, &size, 4);
  EXPECT_THROW(
      {
        try {
          uncompress(bytesOf(cut), expanded, plain.size());
        } catch (const std::runtime_error &e) {
          EXPECT_STREQ(e.what(), "q IPC: a compressed message that ends early");
          throw;
        }
      },
      std::runtime_error);
}

// What doesn't take half of its size or less is not compressed; the rest expands back to itself
TEST(KdbIpc, CompressesByHalf) {
  std::string out = "reused";
  const std::string small = message(object("1 2 3"));
  EXPECT_FALSE(compress(bytesOf(small), out));
  EXPECT_EQ(out, "");
  std::string noise;
  uint64_t state = 1;
  for (int i = 0; i < 4000; ++i) {
    state = state * 6364136223846793005u + 1442695040888963407u;
    noise.push_back(char(state >> 56));
  }
  const std::string random = written([&](Writer &w) { w.chars(noise); });
  EXPECT_FALSE(compress(bytesOf(message(random)), out));
  EXPECT_EQ(out, "");

  std::string plain;
  Writer writer(plain);
  writer.begin(MessageType::Sync);
  writer.table();
  writer.symbols(3);
  for (const char *name : {"time", "sym", "price"}) {
    writer.symbolItem(name);
  }
  writer.list(3);
  constexpr int Rows = 5000;
  std::byte *times = writer.vector(Type::Timestamp, Rows);
  for (int64_t i = 0; i < Rows; ++i) {
    const int64_t time = 851558400000000000 + i * 1237;
    std::memcpy(times + 8 * i, &time, 8);
  }
  writer.symbols(Rows);
  for (int i = 0; i < Rows; ++i) {
    writer.symbolItem(i % 3 == 0 ? "AAPL" : i % 3 == 1 ? "MSFT" : "IBM");
  }
  std::byte *prices = writer.vector(Type::Float, Rows);
  for (int i = 0; i < Rows; ++i) {
    const double price = 100 + (i % 17) * 0.25;
    std::memcpy(prices + 8 * i, &price, 8);
  }
  writer.end();
  ASSERT_TRUE(compress(bytesOf(plain), out));
  EXPECT_LE(out.size(), plain.size() / 2);
  EXPECT_EQ(readHeader(bytesOf(out)).type, MessageType::Sync);
  std::string expanded;
  uncompress(bytesOf(out), expanded, plain.size());
  EXPECT_TRUE(expanded == plain);
  EXPECT_EQ(readMessage(bytesOf(expanded)).size(), uint32_t(Rows));
  EXPECT_THROW(uncompress(bytesOf(out), expanded, plain.size() - 1), std::runtime_error);
}

// A compressed message that isn't q's is refused: cut, copies before its start or past its end, too large
TEST(KdbIpc, UncompressErrors) {
  const auto error = [](const std::string &bytes, size_t maxSize = 1 << 20) -> std::string {
    std::string out;
    try {
      uncompress(bytesOf(bytes), out, maxSize);
    } catch (const std::runtime_error &e) {
      return e.what();
    }
    return "";
  };
  const std::string object = unhex(Compressed[1].hex);
  EXPECT_EQ(error(message(object, MessageType::Async, true)), "");
  for (size_t size = 4; size < object.size(); ++size) { // the short ones can't expand to 2031 bytes
    EXPECT_NE(error(message(object.substr(0, size), MessageType::Async, true)), "") << size;
  }
  EXPECT_EQ(error(message(object.substr(0, object.size() - 1), MessageType::Async, true)),
            "q IPC: a compressed message that ends early");
  EXPECT_EQ(error(message(object, MessageType::Async, true), 2030),
            "q IPC: a compressed message that expands to 2031 bytes, more than 2030 or less than 10");
  EXPECT_EQ(error(message(unhex("09000000") + object.substr(4), MessageType::Async, true)),
            "q IPC: a compressed message that expands to 9 bytes, more than 1048576 or less than 10");
  EXPECT_EQ(error(message(unhex("FFFFFF7F") + object.substr(4), MessageType::Async, true), size_t(1) << 40),
            "q IPC: a compressed message of 63 bytes can't expand to 2147483647");
  // a copy first: no pair to copy yet
  EXPECT_EQ(error(message(unhex("20000000"
                                "01"
                                "0000"),
                          MessageType::Async, true)),
            "q IPC: a compressed message that copies bytes it hasn't written");
  // 2 bytes, then a copy of them and 255 more into 24
  EXPECT_EQ(error(message(unhex("18000000"
                                "04"
                                "0B00"
                                "0BFF"),
                          MessageType::Async, true)),
            "q IPC: a compressed message that writes past its size");
  EXPECT_EQ(error(message(unhex("18000000"
                                "04"
                                "0B00"
                                "0B0C"),
                          MessageType::Async, true)),
            "");
  EXPECT_EQ(error(message(object)), "q IPC: uncompress() of a message that isn't compressed");
  std::string longer = message(object, MessageType::Async, true) + "x";
  EXPECT_EQ(error(longer), "q IPC: a message of 64 bytes whose header says 63");
}

// Messages that aren't q's: each is refused with what is wrong
TEST(KdbIpc, ReadErrors) {
  for (const Example &example : Examples) { // cut anywhere, or longer
    const std::string bytes = unhex(example.hex);
    for (size_t size = 2; size < bytes.size(); ++size) {
      EXPECT_NE(readError(bytes.substr(0, size)), "") << example.expression << " cut at " << size;
    }
    EXPECT_EQ(readError(bytes + "\x01"), "q IPC: 1 bytes after the object of a message") << example.expression;
  }
  EXPECT_EQ(readError("\x07\x00\x02\x00\x00\x00\x01"sv), "q IPC: the message ends in an object of type 7");
  EXPECT_EQ(readError("\x07\x00\xFF\xFF\xFF\xFF"sv), "q IPC: a count of -1 in an object of type 7");
  EXPECT_EQ(readError("\x07\x00\x01\x00"sv), "q IPC: the message ends in an object of type 7");
  // The strings of a list, walked without a call of read() for each: one that ends after the message, one of a count
  // below 0, then two that end with it, as a column of strings
  const std::string a = std::string("\x00\x00\x02\x00\x00\x00\x0A\x00\x01\x00\x00\x00"sv) + "a"; // ("a"; the second)
  EXPECT_EQ(readError(a + std::string("\x0A\x00\x03\x00\x00\x00"sv) + "bc"),
            "q IPC: the message ends in an object of type 10");
  EXPECT_EQ(readError(a + std::string("\x0A\x00\xFF\xFF\xFF\xFF"sv)), "q IPC: a count of -1 in an object of type 10");
  EXPECT_EQ(readError(a + std::string("\x0A\x00\x02\x00\x00\x00"sv) + "bc"), "");
  EXPECT_EQ(readError(a + std::string("\x0A\x00\x02\x00\x00\x00"sv) + "bc" + std::string(1, '\0')),
            "q IPC: 1 bytes after the object of a message");
  EXPECT_EQ(readError("\xF9\x01\x00\x00\x00"sv), "q IPC: the message ends in an object of type -7");
  EXPECT_EQ(readError("\xF5\x61\x62"sv), "q IPC: the message ends in the text of an object of type -11");
  EXPECT_EQ(readError("\x0B\x00\x02\x00\x00\x00\x61\x00\x62"sv),
            "q IPC: the message ends in the text of an object of type 11");
  EXPECT_EQ(readError("\x80\x61"sv), "q IPC: the message ends in the text of an object of type -128");
  EXPECT_EQ(readError("\x03\x00\x00\x00\x00\x00"sv), "q IPC: an object of type 3");
  EXPECT_EQ(readError("\xFD\x00"sv), "q IPC: an object of type -3");
  EXPECT_EQ(readError("\xEC\x00\x00\x00\x00"sv), "q IPC: an enumeration (type -20): value in q gives its symbols");
  EXPECT_EQ(readError("\xB4\x00\x00\x00\x00"sv), "q IPC: an enumeration (type -76): value in q gives its symbols");
  EXPECT_EQ(readError("\xB3\x00"sv), "q IPC: an object of type -77");
  EXPECT_EQ(readError("\x14\x00\x00\x00\x00\x00"sv), "q IPC: an enumeration (type 20): value in q gives its symbols");
  EXPECT_EQ(readError("\x4C\x00\x00\x00\x00\x00"sv), "q IPC: an enumeration (type 76): value in q gives its symbols");
  EXPECT_EQ(readError("\x4D\x00\x00\x00\x00\x00"sv), "q IPC: an object of type 77");
  EXPECT_EQ(readError("\x70\x00"sv), "q IPC: an object of type 112");
  EXPECT_EQ(readError("\x7E\x00"sv), "q IPC: an object of type 126");
  EXPECT_EQ(readError("\x64\x00\x07\x00\x00\x00\x00\x00"sv), "q IPC: a lambda of an object of type 7, not of its text");
  EXPECT_EQ(readError("\x64\x00\xF6\x61"sv), "q IPC: a lambda of an object of type -10, not of its text");

  const auto table = [](const std::string &names, const std::string &columns) {
    return readError(std::string("\x62\x00\x63"sv) + names + columns);
  };
  const std::string ab = written([](Writer &w) {
    w.symbols(2);
    w.symbolItem("a");
    w.symbolItem("b");
  });
  const auto columns = [](const std::function<void(Writer &)> &write) { return written(write); };
  const auto longs = [](Writer &w, uint32_t count) { w.vector(Type::Long, count); };
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(2);
                    longs(w, 2);
                    longs(w, 2);
                  })),
            "");
  EXPECT_EQ(readError("\x62\x00\x07\x00\x00\x00\x00\x00"sv), "q IPC: a table of an object of type 7, not of a dict");
  EXPECT_EQ(table(columns([&](Writer &w) { longs(w, 2); }), columns([&](Writer &w) {
                    w.list(2);
                    longs(w, 2);
                    longs(w, 2);
                  })),
            "q IPC: a table whose column names are an object of type 7");
  EXPECT_EQ(table(columns([](Writer &w) { w.symbol("a"); }), columns([&](Writer &w) {
                    w.list(1);
                    longs(w, 2);
                  })),
            "q IPC: a table whose column names are an object of type -11");
  EXPECT_EQ(table(ab, columns([&](Writer &w) { longs(w, 2); })),
            "q IPC: a table whose columns are an object of type 7");
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(1);
                    longs(w, 2);
                  })),
            "q IPC: a table of 2 column names and 1 columns");
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(2);
                    longs(w, 2);
                    w.atom(Type::Long, int64_t(1));
                  })),
            "q IPC: a table whose column 1 is an object of type -7");
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(2);
                    w.dict();
                    longs(w, 2);
                    longs(w, 2);
                    longs(w, 2);
                  })),
            "q IPC: a table whose column 0 is an object of type 99");
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(2);
                    longs(w, 2);
                    longs(w, 3);
                  })),
            "q IPC: a table of columns of 2 and 3 rows");
  EXPECT_EQ(table(ab, columns([&](Writer &w) {
                    w.list(2);
                    w.list(2);
                    longs(w, 1);
                    w.symbol("x");
                    w.chars("ab");
                  })),
            "");

  const auto nested = [](int depth) {
    return written([&](Writer &w) {
      for (int i = 0; i < depth; ++i) {
        w.list(1);
      }
      w.atom(Type::Long, int64_t(depth));
    });
  };
  EXPECT_EQ(readError(nested(MaxDepth)), "");
  EXPECT_EQ(readError(nested(MaxDepth + 1)), "q IPC: objects nested deeper than 256");
  const std::string deep = message(nested(MaxDepth));
  Object read = readMessage(bytesOf(deep));
  for (int i = 0; i < MaxDepth; ++i) {
    read = read.objects()[0];
  }
  EXPECT_EQ(read.at<int64_t>(0), MaxDepth);
}

TEST(KdbIpc, Headers) {
  const auto error = [](std::string bytes) -> std::string {
    try {
      readHeader(bytesOf(bytes));
    } catch (const std::runtime_error &e) {
      return e.what();
    }
    return "";
  };
  const std::string one = message(object("1"), MessageType::Sync);
  EXPECT_EQ(error(one), "");
  const Header header = readHeader(bytesOf(one));
  EXPECT_EQ(header.type, MessageType::Sync);
  EXPECT_FALSE(header.compressed);
  EXPECT_EQ(header.size, 17u);
  EXPECT_EQ(error(one.substr(0, 7)), "q IPC: a header of 7 bytes");
  EXPECT_EQ(error('\0' + one.substr(1)), "q IPC: a message in big endian");
  EXPECT_EQ(error('\2' + one.substr(1)), "q IPC: a message of byte order 2");
  EXPECT_EQ(error(one.substr(0, 1) + '\3' + one.substr(2)), "q IPC: a message of type 3");
  EXPECT_EQ(error(one.substr(0, 2) + '\2' + one.substr(3)), "q IPC: a message of compression 2");
  EXPECT_EQ(error(one.substr(0, 4) + unhex("00000080")), "q IPC: a message of 2147483648 bytes, more than 2 GiB");
  EXPECT_EQ(error(one.substr(0, 4) + unhex("09000000")), "q IPC: a message of 9 bytes, too short for an object");
  EXPECT_EQ(error(one.substr(0, 4) + unhex("0A000000")), "");
  EXPECT_EQ(error(message("123", MessageType::Async, true)), "q IPC: a message of 11 bytes, too short for its size");

  const auto messageError = [](const std::string &bytes) -> std::string {
    try {
      readMessage(bytesOf(bytes));
    } catch (const std::runtime_error &e) {
      return e.what();
    }
    return "";
  };
  EXPECT_EQ(messageError(one + "x"), "q IPC: a message of 18 bytes whose header says 17");
  EXPECT_EQ(messageError(one.substr(0, 16)), "q IPC: a message of 16 bytes whose header says 17");
  EXPECT_EQ(messageError(message(object("1"), MessageType::Async, true)),
            "q IPC: a compressed message: uncompress() it first");
}
