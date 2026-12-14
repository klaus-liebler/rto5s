// SPDX-License-Identifier: MIT
namespace BestBinaryBuffers.Model;

// Field hierarchy instead of one record with many optional properties -- makes codegen (switch/pattern
// matching in the generators) explicit per field kind, same rationale as the JSON-schema generator this
// library replaces.
public abstract record FieldBase(string Name, string? Description);

// IsSigned drives the TS-side choice between getUint*/getInt* (DataView). IsFloat needs its own
// encoding path (bit pattern via memcpy/DataView.getFloat32, NOT an integer bitshift cast -- a numeric
// cast to uint32_t would perform a VALUE conversion instead of a bit reinterpretation and destroy the
// value, e.g. (uint32_t)3.14f == 3, not the IEEE754 bit pattern).
public sealed record FixedField(
	string Name,
	string? Description,
	string CppType,
	string TsType,
	int Size,
	bool IsBool,
	bool IsSigned,
	bool IsFloat = false
) : FieldBase(Name, Description);

public sealed record EnumRefField(string Name, string? Description, EnumDef Enum) : FieldBase(Name, Description);

public sealed record StructRefField(string Name, string? Description, StructDef Struct) : FieldBase(Name, Description);

// Always null-terminated on the wire (UTF-8 bytes + 0x00) -- no length prefix. MaxLength is the
// [BinaryMaxEncodedByteLength]-declared upper bound in encoded bytes, NOT counting the trailing NUL --
// mandatory (not merely advisory): it's the only thing that makes a message's/class's worst-case
// encoded size finite, and CppGenerator's <Message>_MAX_SIZE computation depends on every
// StringField carrying one (see SchemaValidation).
public sealed record StringField(string Name, string? Description, int MaxLength) : FieldBase(Name, Description);

// [BinaryCount(N)] on a Struct/Class field -- N identical fixed values back to back (a C array), e.g. a
// 6-byte MAC address as "byte[] Mac" with [BinaryCount(6)] instead of 6 individually named fields.
// Stays a fixed-size field type (size = element size * count), never wire-prefixed.
public sealed record RepeatedField(string Name, string? Description, FieldBase Element, int Count) : FieldBase(Name, Description);

// Message-only. Count-prefixed (ushort) array of elements with a compile-time-known fixed size (Element
// is a FixedField/EnumRefField/StructRefField "prototype" describing the element's wire shape -- its own
// Name is irrelevant, codegen always addresses "payload.<ArrayField.Name>[i]"). Self-terminating on
// decode (exact byte length is computable from count*elementSize), so -- unlike PolymorphicArrayField --
// it may appear anywhere in a message's field list, not just trailing. MaxCount is the mandatory
// [BinaryMaxItemCount]-declared upper bound on element count (see StringField's MaxLength comment for why
// it's mandatory, not advisory).
public sealed record UniformPackedArrayField(string Name, string? Description, FieldBase Element, int MaxCount) : FieldBase(Name, Description);

// Message-only. Count-prefixed (ushort) array of null-terminated strings. Each element is
// self-terminating (scan for 0x00), so decoding the whole array is eager but still fully determines its
// own byte length -- may appear anywhere in a message's field list, not just trailing. MaxCount bounds
// the array length ([BinaryMaxItemCount]), MaxElementLength bounds each string's encoded length
// ([BinaryMaxEncodedByteLength], same unit/meaning as StringField.MaxLength) -- both mandatory, together they're
// what makes this field's worst-case size finite.
public sealed record UniformVariableArrayField(string Name, string? Description, int MaxCount, int MaxElementLength) : FieldBase(Name, Description);

// Message/Class-only. Heterogeneous/polymorphic array: each element is one of several declared classes,
// tagged with a 2-byte classId. Wire: [count:u16][byteLength:u32][elements]. Decoding is DEFERRED
// (Decode() only records count, start and byte length and skips the elements -- actual per-element
// decoding happens later, on demand, via a separate visitor function) to avoid double-parsing. Because
// of the byte-length prefix the field may appear anywhere and several times per owner. (Formerly,
// without that prefix, Decode() had to jump to the end of the frame, so only one such field, as the
// last one, was allowed.)
// MaxCount ([BinaryMaxItemCount], mandatory) bounds the element count; the per-element size used
// against it is the largest Variant's own (recursively computed) encoded size, no separate
// attribute needed for that part.
public sealed record PolymorphicArrayField(string Name, string? Description, IReadOnlyList<ClassDef> Variants, int MaxCount) : FieldBase(Name, Description);

// Like PolymorphicArrayField, but a single element instead of a list (no count prefix) -- for fields
// that are, at runtime, one of several classes without being a list (e.g. "one of three schedule
// variants"). Wire: [byteLength:u32][classId:u16][class fields]; may appear anywhere, like
// PolymorphicArrayField.
public sealed record PolymorphicField(string Name, string? Description, IReadOnlyList<ClassDef> Variants) : FieldBase(Name, Description);
