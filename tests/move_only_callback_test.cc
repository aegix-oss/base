#include "base/move_only_callback.h"

#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

#include "base/tests/test_support.h"

namespace {
using base::MoveOnlyCallback;
static_assert(!std::is_copy_constructible_v<MoveOnlyCallback<int>>);
static_assert(!std::is_copy_assignable_v<MoveOnlyCallback<int>>);
static_assert(std::is_nothrow_move_constructible_v<MoveOnlyCallback<int>>);
static_assert(std::is_nothrow_move_assignable_v<MoveOnlyCallback<int>>);

void Arguments() {
  std::string observed;
  MoveOnlyCallback<std::string> text(
      [&](std::string value) { observed = std::move(value); });
  const std::string original = "borrowed";
  text(original);
  REQUIRE(observed == original && original == "borrowed");
  text(std::string("owned"));
  REQUIRE(observed == "owned");
  text("converted");
  REQUIRE(observed == "converted");
  MoveOnlyCallback<std::unique_ptr<int>> owner(
      [&](std::unique_ptr<int> value) { REQUIRE(*value == 7); });
  auto value = std::make_unique<int>(7);
  owner(std::move(value));
  REQUIRE(!value);
  MoveOnlyCallback<base::StatusOr<int>> result(
      [](base::StatusOr<int> value) { REQUIRE(value.ok() && *value == 9); });
  result(9);
  MoveOnlyCallback<int&> reference([](int& value) { ++value; });
  int count = 0;
  reference(count);
  REQUIRE(count == 1);
}

struct Token {
  int& destroyed;
  ~Token() { ++destroyed; }
};

template <size_t Size, size_t Alignment>
struct alignas(Alignment) Target {
  std::array<std::byte, Size> padding{};
  std::unique_ptr<Token> token;
  int& calls;
  void operator()() { ++calls; }
};

template <size_t Size, size_t Alignment>
void Ownership() {
  int destroyed = 0, calls = 0;
  MoveOnlyCallback<> original(Target<Size, Alignment>{
      {}, std::unique_ptr<Token>(new Token{destroyed}), calls});
  MoveOnlyCallback<> moved(std::move(original));
  REQUIRE(!original && moved && destroyed == 0);
  moved();
  MoveOnlyCallback<> assigned(
      [token = std::unique_ptr<Token>(new Token{destroyed})] {});
  assigned = std::move(moved);
  REQUIRE(!moved && assigned && destroyed == 1);
  assigned();
  auto& same = assigned;
  assigned = std::move(same);
  assigned();
  assigned.Reset();
  assigned.Reset();
  REQUIRE(!assigned && destroyed == 2 && calls == 3);
}

void EmptyAndExceptions() {
  MoveOnlyCallback<> empty;
  MoveOnlyCallback<> null(nullptr);
  void (*function)() = nullptr;
  MoveOnlyCallback<> pointer(function);
  std::function<void()> no_function;
  MoveOnlyCallback<> wrapped(no_function);
  REQUIRE(!empty && !null && !pointer && !wrapped);
  MoveOnlyCallback<> throwing([] { throw std::runtime_error("callback"); });
  bool caught = false;
  try {
    throwing();
  } catch (const std::runtime_error&) {
    caught = true;
  }
  REQUIRE(caught && throwing);
  throwing = std::move(empty);
  REQUIRE(!throwing);
}

void CopyableTarget() {
  struct Counter {
    int value = 0;
    void operator()(int& observed) { observed = ++value; }
  } target;
  MoveOnlyCallback<int&> callback(target);
  int observed = 0;
  callback(observed);
  REQUIRE(observed == 1 && target.value == 0);
  callback(observed);
  REQUIRE(observed == 2 && target.value == 0);
}
}  // namespace

int main() {
  Arguments();
  Ownership<1, alignof(void*)>();
  Ownership<256, alignof(void*)>();
  Ownership<1, 128>();
  EmptyAndExceptions();
  CopyableTarget();
}
