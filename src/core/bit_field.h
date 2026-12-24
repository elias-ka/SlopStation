#pragma once

#include "base.h"

#include <type_traits>

// A portable bitfield view over one storage word.
//
// Fields are located by bit position from the least-significant bit of the
// storage word, so extraction and insertion are plain shifts and masks with
// identical results on every supported compiler and byte order. Use as union
// members beside the raw storage word:
//
//     union {
//         u32 packed;
//         BitField<0, 7, u32> id;
//         BitField<7, 5, u32> rs;
//     };
//
// Reading a field converts implicitly to T; assigning from T inserts the
// masked value. Copy-assignment between fields is deleted: the defaulted
// operation would copy the whole storage word and clobber neighbouring
// fields, so `a.rs = b.rs` is a compile error instead of a silent bug.
// Copy-construction (reading a field by value) is unaffected.
//
// T may be an unsigned integral, a signed integral (values sign-extend on
// extraction), or an enum class stored through StorageType. StorageType
// defaults to T for integral types and to the underlying type for enums.

namespace bit_field_detail {

template <typename T>
using effective_type =
    std::conditional_t<std::is_enum_v<T>, std::underlying_type<T>,
                       std::type_identity<T>>::type;

} // namespace bit_field_detail

template <u32 Position, u32 Bits, typename T,
          typename StorageType = bit_field_detail::effective_type<T>>
struct BitField {
  using EffectiveT = bit_field_detail::effective_type<T>;
  using StorageTypeU = std::make_unsigned_t<StorageType>;
  static constexpr u32 storage_bits = 8 * (u32)sizeof(StorageType);

  static_assert(Bits > 0, "BitField width must be nonzero");
  static_assert(Position < storage_bits, "BitField position out of range");
  static_assert(Position + Bits <= storage_bits,
                "BitField extends past the storage word");
  static_assert(Bits <= 8 * (u32)sizeof(EffectiveT),
                "BitField wider than its value type");
  static_assert(sizeof(T) <= sizeof(StorageType),
                "BitField value type wider than its storage");
  static_assert(std::is_integral_v<T> || std::is_enum_v<T>,
                "BitField value type must be integral or enum");
  static_assert(std::is_integral_v<StorageType> &&
                    !std::is_same_v<StorageType, bool>,
                "BitField storage must be a non-bool integral type");
  static_assert(!std::is_same_v<T, bool>,
                "BitField with bool value type; use a 1-bit unsigned field");
  static_assert(std::is_trivially_copyable_v<T>,
                "BitField value type must be trivially copyable");

  BitField() = default;
  BitField(BitField const&) = default;
  BitField& operator=(BitField const&) = delete;
  // A value constructor would be ambiguous (whole storage or just this
  // field?); assignment inserts into the field and is the only way in.
  BitField(T value) = delete;

  constexpr T value() const {
    if constexpr (std::is_signed_v<EffectiveT>) {
      using Signed = std::make_signed_t<StorageTypeU>;
      StorageTypeU shifted = static_cast<StorageTypeU>(storage)
                             << (storage_bits - Position - Bits);
      return static_cast<T>(static_cast<EffectiveT>(
          static_cast<Signed>(shifted) >> (storage_bits - Bits)));
    } else {
      return static_cast<T>(static_cast<EffectiveT>(
          (static_cast<StorageTypeU>(storage) & mask) >> Position));
    }
  }

  constexpr operator T() const { return value(); }

  BitField& operator=(T new_value) {
    StorageTypeU inserted =
        (static_cast<StorageTypeU>(static_cast<EffectiveT>(new_value))
         << Position) &
        mask;
    storage = static_cast<StorageType>(
        (static_cast<StorageTypeU>(storage) & ~mask) | inserted);
    return *this;
  }

  BitField& operator|=(T rhs) {
    return *this = static_cast<T>(static_cast<EffectiveT>(value()) |
                                  static_cast<EffectiveT>(rhs));
  }

  BitField& operator&=(T rhs) {
    return *this = static_cast<T>(static_cast<EffectiveT>(value()) &
                                  static_cast<EffectiveT>(rhs));
  }

private:
  static constexpr StorageTypeU make_mask() {
    if constexpr (Bits >= storage_bits) {
      return ~StorageTypeU{0};
    } else {
      return ((StorageTypeU{1} << Bits) - StorageTypeU{1}) << Position;
    }
  }

  static constexpr StorageTypeU mask = make_mask();
  StorageType storage;
};
