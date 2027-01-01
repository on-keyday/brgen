/*license*/
#pragma once

// The package that the packages of ebm2ada call. It does not depend on the .bgn, so a program that
// has several of them keeps one copy (--no-runtime leaves it out).
namespace ebm2ada {
    constexpr auto runtime_spec = R"BGN(--  The runtime of the packages that ebm2ada writes. It is the same for every .bgn: a program needs it once.
with Interfaces;
private with Ada.Finalization;

package Bgn
  with SPARK_Mode
is
   use type Interfaces.Unsigned_8;
   use type Interfaces.Unsigned_16;
   use type Interfaces.Unsigned_32;
   use type Interfaces.Unsigned_64;
   use type Interfaces.Integer_8;
   use type Interfaces.Integer_16;
   use type Interfaces.Integer_32;
   use type Interfaces.Integer_64;
   use type Interfaces.IEEE_Float_32;
   use type Interfaces.IEEE_Float_64;

   subtype U8 is Interfaces.Unsigned_8;
   subtype U16 is Interfaces.Unsigned_16;
   subtype U32 is Interfaces.Unsigned_32;
   subtype U64 is Interfaces.Unsigned_64;
   subtype I8 is Interfaces.Integer_8;
   subtype I16 is Interfaces.Integer_16;
   subtype I32 is Interfaces.Integer_32;
   subtype I64 is Interfaces.Integer_64;
   subtype F32 is Interfaces.IEEE_Float_32;
   subtype F64 is Interfaces.IEEE_Float_64;

   type Bytes is array (Natural range <>) of U8;

   ------------
   -- Status --
   ------------

   type Text is access constant String;

   type Error_Kind is
     (None,          --  no error
      Unspecified,
      Short_Input,   --  the input ended: more bytes may make it decode
      Invalid,       --  the input is wrong: more bytes do not help
      Bad_Value,     --  the value cannot be encoded
      Short_Output,  --  the output is as long as it can be
      Unsupported);  --  the generated code cannot do it yet

   --  What a decode or an encode gives, and why it failed. It has no discriminant: a procedure could
   --  then set it only for a caller that proves that its variable is not constrained.
   type Status is record
      Ok      : Boolean := True;
      Kind    : Error_Kind := None;
      Path    : Text := null;  --  where: the format and the field, with the names of the .bgn
      Message : Text := null;  --  what
      Needed  : U64 := 0;      --  if the input or the output ended: the bytes that it had to have,
      Left    : U64 := 0;      --  those that it had,
      Offset  : U64 := 0;      --  and the index of the first of them. Needed is 0 for other errors
   end record;

   Success : constant Status := (Ok => True, others => <>);

   --  "Packet.data: input ends: 3 bytes needed at offset 13, 1 left"
   function Image (St : Status) return String;

   -----------
   -- Input --
   -----------

   --  Where a decode is in its input: Pos is the index of the next byte, Limit the one after the last
   --  Fixed: the input is a range whose length is known, so that more bytes do not come
   type Cursor is record
      Pos   : Natural := 0;
      Limit : Natural := 0;
      Fixed : Boolean := False;
   end record;

   --  The last index of the input must be below Natural'Last
   function Valid (Data : Bytes; Input : Cursor) return Boolean
   is (Data'Last < Natural'Last
       and then Input.Pos <= Input.Limit
       and then (Input.Pos = Input.Limit
                 or else (Input.Pos >= Data'First and then Input.Limit <= Data'Last + 1)));

   --  A decode does not go back, and does not change where the input ends
   function Goes_On (Before, After : Cursor) return Boolean
   is (After.Limit = Before.Limit and then After.Pos >= Before.Pos);

   --  The whole of the input
   function Start (Data : Bytes; Fixed : Boolean := False) return Cursor
   is (if Data'Length = 0 then (Pos => 0, Limit => 0, Fixed => Fixed) else (Pos => Data'First, Limit => Data'Last + 1, Fixed => Fixed))
   with Pre => Data'Last < Natural'Last, Post => Valid (Data, Start'Result) and then Start'Result.Fixed = Fixed;

   function Remaining (Input : Cursor) return U64
   is (U64 (Input.Limit - Input.Pos))
   with Pre => Input.Pos <= Input.Limit;

   -------------
   -- Vectors --
   -------------

   --  The longest vector
   Max_Length : constant U64 := U64 (Natural'Last);

   --  A vector is a value: an assignment copies its elements, and nothing has to be freed. The first
   --  index is 0. The bodies are outside of SPARK: the contracts are what a proof relies on.

   package Byte_Vectors is
      type Vector is private
      with Default_Initial_Condition => Length (Vector) = 0;

      function "=" (Left, Right : Vector) return Boolean
      with Global => null, Post => (if "="'Result then Length (Left) = Length (Right));

      function Length (V : Vector) return U64
      with Global => null, Post => Length'Result <= Max_Length;

      function Element (V : Vector; Index : U64) return U8
      with Global => null, Pre => Index < Length (V);

      procedure Replace (V : in out Vector; Index : U64; Value : U8)
      with
        Global => null,
        Always_Terminates,
        Pre    => Index < Length (V),
        Post   => Length (V) = Length (V)'Old and then Element (V, Index) = Value;

      procedure Append (V : in out Vector; Value : U8)
      with
        Global => null,
        Always_Terminates,
        Pre    => Length (V) < Max_Length,
        Post   => Length (V) = Length (V)'Old + 1 and then Element (V, Length (V) - 1) = Value;

      --  The same for a vector of any length: one that is as long as it can be stays, with a failure
      procedure Append (V : in out Vector; Value : U8; St : out Status)
      with
        Global => null,
        Always_Terminates,
        Post   =>
          (St.Ok = (Length (V)'Old < Max_Length)
           and Length (V) = Length (V)'Old + (if St.Ok then 1 else 0))
          and then (if St.Ok then Element (V, Length (V) - 1) = Value);

      procedure Clear (V : in out Vector)
      with Global => null, Always_Terminates, Post => Length (V) = 0;

      function Empty return Vector
      with Global => null, Post => Length (Empty'Result) = 0;

      procedure Append (V : in out Vector; Data : Bytes)
      with
        Global => null,
        Always_Terminates,
        Pre    => U64 (Data'Length) <= Max_Length - Length (V),
        Post   => Length (V) = Length (V)'Old + U64 (Data'Length);

      function To_Vector (Data : Bytes) return Vector
      with Global => null, Pre => Data'Last < Natural'Last, Post => Length (To_Vector'Result) = U64 (Data'Length);

      --  The first index is 0
      function To_Bytes (V : Vector) return Bytes
      with
        Global => null,
        Post   =>
          U64 (To_Bytes'Result'Length) = Length (V)
          and then To_Bytes'Result'First = 0
          and then To_Bytes'Result'Last < Natural'Last;

   private
      pragma SPARK_Mode (Off);

      type Array_Access is access Bytes;

      type Vector is new Ada.Finalization.Controlled with record
         Items : Array_Access;
         Count : Natural := 0;
      end record;

      overriding
      procedure Adjust (V : in out Vector);
      overriding
      procedure Finalize (V : in out Vector);

      function Length (V : Vector) return U64
      is (U64 (V.Count));

      function Empty return Vector
      is (Ada.Finalization.Controlled with Items => null, Count => 0);
   end Byte_Vectors;

   subtype Byte_Vector is Byte_Vectors.Vector;

   --  Of integers, floats and enums
   generic
      type Element_Type is private;
   package Vectors is
      --  Value = Value: not for a NaN, which is not equal to itself
      type Vector is private
      with Default_Initial_Condition => Length (Vector) = 0;

      function "=" (Left, Right : Vector) return Boolean
      with Global => null, Post => (if "="'Result then Length (Left) = Length (Right));

      function Length (V : Vector) return U64
      with Global => null, Post => Length'Result <= Max_Length;

      function Element (V : Vector; Index : U64) return Element_Type
      with Global => null, Pre => Index < Length (V);

      procedure Replace (V : in out Vector; Index : U64; Value : Element_Type)
      with
        Global => null,
        Always_Terminates,
        Pre    => Index < Length (V),
        Post   => Length (V) = Length (V)'Old and then (if Value = Value then Element (V, Index) = Value);

      procedure Append (V : in out Vector; Value : Element_Type)
      with
        Global => null,
        Always_Terminates,
        Pre    => Length (V) < Max_Length,
        Post   => Length (V) = Length (V)'Old + 1 and then (if Value = Value then Element (V, Length (V) - 1) = Value);

      --  The same for a vector of any length: one that is as long as it can be stays, with a failure
      procedure Append (V : in out Vector; Value : Element_Type; St : out Status)
      with
        Global => null,
        Always_Terminates,
        Post   =>
          (St.Ok = (Length (V)'Old < Max_Length)
           and Length (V) = Length (V)'Old + (if St.Ok then 1 else 0))
          and then (if St.Ok and then Value = Value then Element (V, Length (V) - 1) = Value);

      procedure Clear (V : in out Vector)
      with Global => null, Always_Terminates, Post => Length (V) = 0;

      function Empty return Vector
      with Global => null, Post => Length (Empty'Result) = 0;

      --  The element itself, to change a part of it. Not for SPARK. It is there until the vector changes.
      function Ref (V : Vector; Index : U64) return not null access Element_Type
      with SPARK_Mode => Off, Pre => Index < Length (V);

   private
      pragma SPARK_Mode (Off);

      type Element_Array is array (Natural range <>) of aliased Element_Type;

      type Array_Access is access Element_Array;

      --  Items (0 .. Count - 1) are the elements
      type Vector is new Ada.Finalization.Controlled with record
         Items : Array_Access;
         Count : Natural := 0;
      end record;

      overriding
      procedure Adjust (V : in out Vector);
      overriding
      procedure Finalize (V : in out Vector);

      function Length (V : Vector) return U64
      is (U64 (V.Count));

      function Empty return Vector
      is (Ada.Finalization.Controlled with Items => null, Count => 0);
   end Vectors;

   --  Of records: each element has memory of its own, so that a longer vector does not copy them
   generic
      type Element_Type is private;
   package Object_Vectors is
      type Vector is private
      with Default_Initial_Condition => Length (Vector) = 0;

      function "=" (Left, Right : Vector) return Boolean
      with Global => null, Post => (if "="'Result then Length (Left) = Length (Right));

      function Length (V : Vector) return U64
      with Global => null, Post => Length'Result <= Max_Length;

      function Element (V : Vector; Index : U64) return Element_Type
      with Global => null, Pre => Index < Length (V);

      procedure Replace (V : in out Vector; Index : U64; Value : Element_Type)
      with
        Global => null,
        Always_Terminates,
        Pre    => Index < Length (V),
        Post   => Length (V) = Length (V)'Old and then (if Value = Value then Element (V, Index) = Value);

      procedure Append (V : in out Vector; Value : Element_Type)
      with
        Global => null,
        Always_Terminates,
        Pre    => Length (V) < Max_Length,
        Post   => Length (V) = Length (V)'Old + 1 and then (if Value = Value then Element (V, Length (V) - 1) = Value);

      --  The same for a vector of any length: one that is as long as it can be stays, with a failure
      procedure Append (V : in out Vector; Value : Element_Type; St : out Status)
      with
        Global => null,
        Always_Terminates,
        Post   =>
          (St.Ok = (Length (V)'Old < Max_Length)
           and Length (V) = Length (V)'Old + (if St.Ok then 1 else 0))
          and then (if St.Ok and then Value = Value then Element (V, Length (V) - 1) = Value);

      procedure Clear (V : in out Vector)
      with Global => null, Always_Terminates, Post => Length (V) = 0;

      function Empty return Vector
      with Global => null, Post => Length (Empty'Result) = 0;

      --  The element itself, to change a part of it. Not for SPARK. It is there until the vector changes.
      function Ref (V : Vector; Index : U64) return not null access Element_Type
      with SPARK_Mode => Off, Pre => Index < Length (V);

   private
      pragma SPARK_Mode (Off);

      --  A record around it: an object of an allocator keeps its discriminant for ever, a component does not
      type Cell is record
         Value : aliased Element_Type;
      end record;

      type Element_Access is access Cell;
      type Element_Array is array (Natural range <>) of Element_Access;

      type Array_Access is access Element_Array;

      --  Items (0 .. Count - 1) are the elements
      type Vector is new Ada.Finalization.Controlled with record
         Items : Array_Access;
         Count : Natural := 0;
      end record;

      overriding
      procedure Adjust (V : in out Vector);
      overriding
      procedure Finalize (V : in out Vector);

      function Length (V : Vector) return U64
      is (U64 (V.Count));

      function Empty return Vector
      is (Ada.Finalization.Controlled with Items => null, Count => 0);
   end Object_Vectors;

   ----------------
   -- Arithmetic --
   ----------------

   --  + - * of signed integers keep the low bits, as those of the unsigned ones do

   function To_I8 (X : U8) return I8
   with Global => null;
   function Add (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) + U8'Mod (Right)));
   function Sub (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) - U8'Mod (Right)));
   function Mul (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) * U8'Mod (Right)));
   --  The lowest integer / -1 is that integer, and the remainder of it is 0
   function Div (Left, Right : I8) return I8
   is (if Right = -1 then Sub (0, Left) else Left / Right)
   with Pre => Right /= 0;
   function Remainder (Left, Right : I8) return I8
   is (if Right = -1 then 0 else Left rem Right)
   with Pre => Right /= 0;
   function "and" (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) and U8'Mod (Right)));
   function "or" (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) or U8'Mod (Right)));
   function "xor" (Left, Right : I8) return I8
   is (To_I8 (U8'Mod (Left) xor U8'Mod (Right)));
   function "not" (Right : I8) return I8
   is (To_I8 (not U8'Mod (Right)));
   function Shift_Left (X : I8; Amount : U64) return I8
   with Global => null;
   function Shift_Right (X : I8; Amount : U64) return I8
   with Global => null;

   function To_I16 (X : U16) return I16
   with Global => null;
   function Add (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) + U16'Mod (Right)));
   function Sub (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) - U16'Mod (Right)));
   function Mul (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) * U16'Mod (Right)));
   function Div (Left, Right : I16) return I16
   is (if Right = -1 then Sub (0, Left) else Left / Right)
   with Pre => Right /= 0;
   function Remainder (Left, Right : I16) return I16
   is (if Right = -1 then 0 else Left rem Right)
   with Pre => Right /= 0;
   function "and" (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) and U16'Mod (Right)));
   function "or" (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) or U16'Mod (Right)));
   function "xor" (Left, Right : I16) return I16
   is (To_I16 (U16'Mod (Left) xor U16'Mod (Right)));
   function "not" (Right : I16) return I16
   is (To_I16 (not U16'Mod (Right)));
   function Shift_Left (X : I16; Amount : U64) return I16
   with Global => null;
   function Shift_Right (X : I16; Amount : U64) return I16
   with Global => null;

   function To_I32 (X : U32) return I32
   with Global => null;
   function Add (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) + U32'Mod (Right)));
   function Sub (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) - U32'Mod (Right)));
   function Mul (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) * U32'Mod (Right)));
   function Div (Left, Right : I32) return I32
   is (if Right = -1 then Sub (0, Left) else Left / Right)
   with Pre => Right /= 0;
   function Remainder (Left, Right : I32) return I32
   is (if Right = -1 then 0 else Left rem Right)
   with Pre => Right /= 0;
   function "and" (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) and U32'Mod (Right)));
   function "or" (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) or U32'Mod (Right)));
   function "xor" (Left, Right : I32) return I32
   is (To_I32 (U32'Mod (Left) xor U32'Mod (Right)));
   function "not" (Right : I32) return I32
   is (To_I32 (not U32'Mod (Right)));
   function Shift_Left (X : I32; Amount : U64) return I32
   with Global => null;
   function Shift_Right (X : I32; Amount : U64) return I32
   with Global => null;

   function To_I64 (X : U64) return I64
   with Global => null;
   function Add (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) + U64'Mod (Right)));
   function Sub (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) - U64'Mod (Right)));
   function Mul (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) * U64'Mod (Right)));
   function Div (Left, Right : I64) return I64
   is (if Right = -1 then Sub (0, Left) else Left / Right)
   with Pre => Right /= 0;
   function Remainder (Left, Right : I64) return I64
   is (if Right = -1 then 0 else Left rem Right)
   with Pre => Right /= 0;
   function "and" (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) and U64'Mod (Right)));
   function "or" (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) or U64'Mod (Right)));
   function "xor" (Left, Right : I64) return I64
   is (To_I64 (U64'Mod (Left) xor U64'Mod (Right)));
   function "not" (Right : I64) return I64
   is (To_I64 (not U64'Mod (Right)));
   function Shift_Left (X : I64; Amount : U64) return I64
   with Global => null;
   function Shift_Right (X : I64; Amount : U64) return I64
   with Global => null;

   --  A shift by the width of the integer or more leaves 0, or the sign
   function Shift_Left (X : U8; Amount : U64) return U8
   is (if Amount < 8 then Interfaces.Shift_Left (X, Natural (Amount)) else 0);
   function Shift_Right (X : U8; Amount : U64) return U8
   is (if Amount < 8 then Interfaces.Shift_Right (X, Natural (Amount)) else 0);
   function Shift_Left (X : U16; Amount : U64) return U16
   is (if Amount < 16 then Interfaces.Shift_Left (X, Natural (Amount)) else 0);
   function Shift_Right (X : U16; Amount : U64) return U16
   is (if Amount < 16 then Interfaces.Shift_Right (X, Natural (Amount)) else 0);
   function Shift_Left (X : U32; Amount : U64) return U32
   is (if Amount < 32 then Interfaces.Shift_Left (X, Natural (Amount)) else 0);
   function Shift_Right (X : U32; Amount : U64) return U32
   is (if Amount < 32 then Interfaces.Shift_Right (X, Natural (Amount)) else 0);
   function Shift_Left (X : U64; Amount : U64) return U64
   is (if Amount < 64 then Interfaces.Shift_Left (X, Natural (Amount)) else 0);
   function Shift_Right (X : U64; Amount : U64) return U64
   is (if Amount < 64 then Interfaces.Shift_Right (X, Natural (Amount)) else 0);

   function To_Bit (X : Boolean) return U8
   is (if X then 1 else 0);

   ------------
   -- Floats --
   ------------

   --  The bits of a float. An f16 is kept in an F32.
   function F32_From_Bits (X : U32) return F32
   with Global => null;
   function F32_To_Bits (X : F32) return U32
   with Global => null;
   function F64_From_Bits (X : U64) return F64
   with Global => null;
   function F64_To_Bits (X : F64) return U64
   with Global => null;
   function F16_From_Bits (X : U16) return F32
   with Global => null;
   --  The nearest f16, and the even one in the middle
   function F16_To_Bits (X : F64) return U16
   with Global => null;
   --  The same for an f16 that is kept in an F32: a NaN has its bits, which a conversion to F64 can change
   function F16_To_Bits (X : F32) return U16
   with Global => null;

   -------------------------
   -- Reading and writing --
   -------------------------

   --  The order of the bytes of this machine
   function Little_Endian return Boolean
   with Global => null;

   --  An integer or a float of Size bytes. After a failure Input is where it was, and V is 0.

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U8; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 1,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U16; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 2,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U32; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 4,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U64; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 8,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I8; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 1,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I16; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 2,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I32; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 4,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I64; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 8,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out F32; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 4,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out F64; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 8,
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = Size);
   procedure Write (Output : in out Byte_Vector; V : U8; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 1;
   procedure Write (Output : in out Byte_Vector; V : U16; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 2;
   procedure Write (Output : in out Byte_Vector; V : U32; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 4;
   procedure Write (Output : in out Byte_Vector; V : U64; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 8;
   procedure Write (Output : in out Byte_Vector; V : I8; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 1;
   procedure Write (Output : in out Byte_Vector; V : I16; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 2;
   procedure Write (Output : in out Byte_Vector; V : I32; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 4;
   procedure Write (Output : in out Byte_Vector; V : I64; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 8;
   procedure Write (Output : in out Byte_Vector; V : F32; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 4;
   procedure Write (Output : in out Byte_Vector; V : F64; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 8;

   --  Length bytes of the input, or none of them if the input has fewer
   procedure Read_Bytes (Data : Bytes; Input : in out Cursor; Length : U64; V : out Byte_Vector; St : out Status)
   with
     Pre  => Valid (Data, Input),
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then U64 (Input.Pos - Input.Pos'Old) = Length);

   --  All of V
   procedure Read_Bytes (Data : Bytes; Input : in out Cursor; V : out Bytes; St : out Status)
   with
     Pre  => Valid (Data, Input),
     Post => Valid (Data, Input) and then Input.Limit = Input.Limit'Old and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Input.Pos - Input.Pos'Old = V'Length);

   procedure Write_Bytes (Output : in out Byte_Vector; V : Bytes; St : out Status);

   --  The first Length bytes of V, which has to have as many
   procedure Write_Bytes (Output : in out Byte_Vector; V : Byte_Vector; Length : U64; St : out Status);

   --  The failure of a decode that needs Missing bytes more than Input has left, or more than that
   function Input_Lacks (Input : Cursor; Missing : U64) return Status
   with
     Pre  => Input.Pos <= Input.Limit,
     Post => not Input_Lacks'Result.Ok;

   --  Sub is the next Length bytes of Input, and Input is after them
   procedure Sub_Range (Input : in out Cursor; Length : U64; Sub : out Cursor; St : out Status)
   with
     Pre  => Input.Pos <= Input.Limit,
     Post =>
       Sub.Pos <= Sub.Limit
       and then Input.Pos <= Input.Limit
       and then Input.Limit = Input.Limit'Old
       and then Input.Pos >= Input.Pos'Old
       and then (if St.Ok then Sub.Pos = Input.Pos'Old and then Sub.Limit = Input.Pos else Sub.Pos = Sub.Limit);

   --  Sub is Length bytes of Whole, or all of the rest of it, from the byte Offset on
   procedure Sub_Range_At (Whole : Cursor; Offset, Length : U64; Sub : out Cursor; St : out Status)
   with
     Pre  => Whole.Pos <= Whole.Limit,
     Post => Sub.Pos in Whole.Pos .. Whole.Limit and then Sub.Limit in Sub.Pos .. Whole.Limit;
   procedure Sub_Range_At (Whole : Cursor; Offset : U64; Sub : out Cursor; St : out Status)
   with
     Pre  => Whole.Pos <= Whole.Limit,
     Post => Sub.Pos in Whole.Pos .. Whole.Limit and then Sub.Limit = Whole.Limit;

end Bgn;
)BGN";

    constexpr auto runtime_body = R"BGN(with Ada.Unchecked_Conversion;
with Ada.Unchecked_Deallocation;
with System;

package body Bgn
  with SPARK_Mode
is
   End_Of_Input : aliased constant String := "input ends";
   Too_Few_Bytes : aliased constant String := "the number of bytes does not match the length";
   Too_Many : aliased constant String := "a vector is as long as it can be";
   Too_Long : aliased constant String := "output full";

   package body Vectors
     with SPARK_Mode => Off
   is
      procedure Free is new Ada.Unchecked_Deallocation (Element_Array, Array_Access);

      function Checked (V : Vector; Index : U64) return Natural
      is (if Index < U64 (V.Count)
          then Natural (Index)
          else raise Constraint_Error with "the index is out of the vector");

      function Element (V : Vector; Index : U64) return Element_Type
      is (V.Items (Checked (V, Index)));

      function Ref (V : Vector; Index : U64) return not null access Element_Type
      is (V.Items (Checked (V, Index))'Access);

      procedure Replace (V : in out Vector; Index : U64; Value : Element_Type) is
      begin
         V.Items (Checked (V, Index)) := Value;
      end Replace;

      procedure Append (V : in out Vector; Value : Element_Type) is
         Items : Array_Access;
      begin
         if V.Count = Natural'Last then
            raise Constraint_Error with "the vector is too long";
         end if;
         if V.Items = null then
            V.Items := new Element_Array (0 .. 3);
         elsif V.Count = V.Items'Length then
            Items := new Element_Array (0 .. (if V.Count > Natural'Last / 2 then Natural'Last - 1 else V.Count * 2 - 1));
            Items (0 .. V.Count - 1) := V.Items (0 .. V.Count - 1);
            Free (V.Items);
            V.Items := Items;
         end if;
         V.Items (V.Count) := Value;
         V.Count := V.Count + 1;
      end Append;

      procedure Append (V : in out Vector; Value : Element_Type; St : out Status) is
      begin
         if Length (V) < Max_Length then
            Append (V, Value);
            St := Success;
         else
            St := (Ok => False, Kind => Unsupported, Message => Too_Many'Access, others => <>);
         end if;
      end Append;

      procedure Clear (V : in out Vector) is
      begin
         Finalize (V);
      end Clear;

      --  V is empty until its own elements are there: if there is no memory for them, the elements of
      --  the vector it was copied from are not freed with it
      procedure Adjust (V : in out Vector) is
         From  : constant Array_Access := V.Items;
         Count : constant Natural := V.Count;
      begin
         V.Items := null;
         V.Count := 0;
         if Count > 0 then
            V.Items := new Element_Array'(From (0 .. Count - 1));
            V.Count := Count;
         end if;
      end Adjust;

      procedure Finalize (V : in out Vector) is
      begin
         if V.Items /= null then
            Free (V.Items);
         end if;
         V.Count := 0;
      end Finalize;

      function "=" (Left, Right : Vector) return Boolean
      is (Left.Count = Right.Count
          and then (for all I in 0 .. Left.Count - 1 => Left.Items (I) = Right.Items (I)));
   end Vectors;

   package body Object_Vectors
     with SPARK_Mode => Off
   is
      procedure Free is new Ada.Unchecked_Deallocation (Element_Array, Array_Access);
      procedure Free is new Ada.Unchecked_Deallocation (Cell, Element_Access);

      procedure Free_All (Items : in out Array_Access; Count : Natural) is
      begin
         for I in 0 .. Count - 1 loop
            Free (Items (I));
         end loop;
         Free (Items);
      end Free_All;

      function Checked (V : Vector; Index : U64) return Natural
      is (if Index < U64 (V.Count)
          then Natural (Index)
          else raise Constraint_Error with "the index is out of the vector");

      function Element (V : Vector; Index : U64) return Element_Type
      is (V.Items (Checked (V, Index)).Value);

      function Ref (V : Vector; Index : U64) return not null access Element_Type
      is (V.Items (Checked (V, Index)).Value'Access);

      --  A cell with a copy of Value. Not as the value of the allocator: if there is no memory for a
      --  part of it, nothing frees the rest
      function Cell_Of (Value : Element_Type) return Element_Access is
         Item : Element_Access := new Cell;
      begin
         Item.Value := Value;
         return Item;
      exception
         when others =>
            Free (Item);
            raise;
      end Cell_Of;

      --  Value can hold V, or be a part of it: the copy is complete before V changes
      procedure Replace (V : in out Vector; Index : U64; Value : Element_Type) is
         Place : constant Natural := Checked (V, Index);
         Item  : constant Element_Access := Cell_Of (Value);
         Old   : Element_Access := V.Items (Place);
      begin
         V.Items (Place) := Item;
         Free (Old);
      end Replace;

      procedure Append (V : in out Vector; Value : Element_Type) is
         Item  : Element_Access;
         Items : Array_Access;
      begin
         if V.Count = Natural'Last then
            raise Constraint_Error with "the vector is too long";
         end if;
         if V.Items = null then
            V.Items := new Element_Array (0 .. 3);
         elsif V.Count = V.Items'Length then
            Items := new Element_Array (0 .. (if V.Count > Natural'Last / 2 then Natural'Last - 1 else V.Count * 2 - 1));
            Items (0 .. V.Count - 1) := V.Items (0 .. V.Count - 1);
            Free (V.Items);
            V.Items := Items;
         end if;
         Item := Cell_Of (Value);
         V.Items (V.Count) := Item;
         V.Count := V.Count + 1;
      end Append;

      procedure Append (V : in out Vector; Value : Element_Type; St : out Status) is
      begin
         if Length (V) < Max_Length then
            Append (V, Value);
            St := Success;
         else
            St := (Ok => False, Kind => Unsupported, Message => Too_Many'Access, others => <>);
         end if;
      end Append;

      procedure Clear (V : in out Vector) is
      begin
         Finalize (V);
      end Clear;

      --  V is empty until its own elements are there: if there is no memory for them, the elements of
      --  the vector it was copied from are not freed with it
      procedure Adjust (V : in out Vector) is
         From  : constant Array_Access := V.Items;
         Count : constant Natural := V.Count;
      begin
         V.Items := null;
         V.Count := 0;
         if Count > 0 then
            V.Items := new Element_Array (0 .. Count - 1);
            for I in 0 .. Count - 1 loop
               V.Items (I) := new Cell;
               V.Count := I + 1;
               V.Items (I).Value := From (I).Value;
            end loop;
         end if;
      exception
         when others =>
            --  nothing finalizes an object whose Adjust fails
            Finalize (V);
            raise;
      end Adjust;

      procedure Finalize (V : in out Vector) is
      begin
         if V.Items /= null then
            Free_All (V.Items, V.Count);
         end if;
         V.Count := 0;
      end Finalize;

      function "=" (Left, Right : Vector) return Boolean
      is (Left.Count = Right.Count
          and then (for all I in 0 .. Left.Count - 1 => Left.Items (I).Value = Right.Items (I).Value));
   end Object_Vectors;

   package body Byte_Vectors
     with SPARK_Mode => Off
   is
      procedure Free is new Ada.Unchecked_Deallocation (Bytes, Array_Access);

      function Checked (V : Vector; Index : U64) return Natural
      is (if Index < U64 (V.Count)
          then Natural (Index)
          else raise Constraint_Error with "the index is out of the vector");

      function Element (V : Vector; Index : U64) return U8
      is (V.Items (Checked (V, Index)));

      procedure Replace (V : in out Vector; Index : U64; Value : U8) is
      begin
         V.Items (Checked (V, Index)) := Value;
      end Replace;

      procedure Append (V : in out Vector; Value : U8) is
      begin
         if V.Items /= null and then V.Count < V.Items'Length then
            V.Items (V.Count) := Value;
            V.Count := V.Count + 1;
         else
            Append (V, [0 => Value]);
         end if;
      end Append;

      procedure Append (V : in out Vector; Value : U8; St : out Status) is
      begin
         if Length (V) < Max_Length then
            Append (V, Value);
            St := Success;
         else
            St := (Ok => False, Kind => Unsupported, Message => Too_Many'Access, others => <>);
         end if;
      end Append;

      procedure Clear (V : in out Vector) is
      begin
         Finalize (V);
      end Clear;

      function To_Vector (Data : Bytes) return Vector is
      begin
         return V : Vector do
            Append (V, Data);
         end return;
      end To_Vector;

      procedure Append (V : in out Vector; Data : Bytes) is
         Items : Array_Access;
         Count : Natural;
      begin
         if Data'Length = 0 then
            return;
         end if;
         if Data'Length > Natural'Last - V.Count then
            raise Constraint_Error with "the vector is too long";
         end if;
         Count := V.Count + Data'Length;
         if V.Items = null then
            V.Items := new Bytes (0 .. Count - 1);
         elsif Count > V.Items'Length then
            Items :=
              new Bytes
                (0
                 .. (if V.Items'Length > Natural'Last / 2 then Natural'Last - 1 else Natural'Max (Count, V.Items'Length * 2) - 1));
            Items (0 .. V.Count - 1) := V.Items (0 .. V.Count - 1);
            Free (V.Items);
            V.Items := Items;
         end if;
         V.Items (V.Count .. Count - 1) := Data;
         V.Count := Count;
      end Append;

      function To_Bytes (V : Vector) return Bytes
      is (if V.Count = 0 then [0 .. -1 => 0] else V.Items (0 .. V.Count - 1));

      procedure Adjust (V : in out Vector) is
         From  : constant Array_Access := V.Items;
         Count : constant Natural := V.Count;
      begin
         V.Items := null;
         V.Count := 0;
         if Count > 0 then
            V.Items := new Bytes'(From (0 .. Count - 1));
            V.Count := Count;
         end if;
      end Adjust;

      procedure Finalize (V : in out Vector) is
      begin
         Free (V.Items);
         V.Count := 0;
      end Finalize;

      function "=" (Left, Right : Vector) return Boolean
      is (Left.Count = Right.Count
          and then (Left.Count = 0 or else Left.Items (0 .. Left.Count - 1) = Right.Items (0 .. Right.Count - 1)));
   end Byte_Vectors;

   function To_I8_Bits is new Ada.Unchecked_Conversion (U8, I8);
   function To_I8 (X : U8) return I8
   is (To_I8_Bits (X));
   function Shift_Left (X : I8; Amount : U64) return I8
   is (To_I8 (Shift_Left (U8'Mod (X), Amount)));
   function Shift_Right (X : I8; Amount : U64) return I8
   is (To_I8 (Interfaces.Shift_Right_Arithmetic (U8'Mod (X), Natural (U64'Min (Amount, 7)))));

   function To_I16_Bits is new Ada.Unchecked_Conversion (U16, I16);
   function To_I16 (X : U16) return I16
   is (To_I16_Bits (X));
   function Shift_Left (X : I16; Amount : U64) return I16
   is (To_I16 (Shift_Left (U16'Mod (X), Amount)));
   function Shift_Right (X : I16; Amount : U64) return I16
   is (To_I16 (Interfaces.Shift_Right_Arithmetic (U16'Mod (X), Natural (U64'Min (Amount, 15)))));

   function To_I32_Bits is new Ada.Unchecked_Conversion (U32, I32);
   function To_I32 (X : U32) return I32
   is (To_I32_Bits (X));
   function Shift_Left (X : I32; Amount : U64) return I32
   is (To_I32 (Shift_Left (U32'Mod (X), Amount)));
   function Shift_Right (X : I32; Amount : U64) return I32
   is (To_I32 (Interfaces.Shift_Right_Arithmetic (U32'Mod (X), Natural (U64'Min (Amount, 31)))));

   function To_I64_Bits is new Ada.Unchecked_Conversion (U64, I64);
   function To_I64 (X : U64) return I64
   is (To_I64_Bits (X));
   function Shift_Left (X : I64; Amount : U64) return I64
   is (To_I64 (Shift_Left (U64'Mod (X), Amount)));
   function Shift_Right (X : I64; Amount : U64) return I64
   is (To_I64 (Interfaces.Shift_Right_Arithmetic (U64'Mod (X), Natural (U64'Min (Amount, 63)))));

   function F32_From_Bits_Conversion is new Ada.Unchecked_Conversion (U32, F32);
   function F32_To_Bits_Conversion is new Ada.Unchecked_Conversion (F32, U32);
   function F64_From_Bits_Conversion is new Ada.Unchecked_Conversion (U64, F64);
   function F64_To_Bits_Conversion is new Ada.Unchecked_Conversion (F64, U64);

   function F32_From_Bits (X : U32) return F32
   is (F32_From_Bits_Conversion (X));
   function F32_To_Bits (X : F32) return U32
   is (F32_To_Bits_Conversion (X));
   function F64_From_Bits (X : U64) return F64
   is (F64_From_Bits_Conversion (X));
   function F64_To_Bits (X : F64) return U64
   is (F64_To_Bits_Conversion (X));

   function F16_From_Bits (X : U16) return F32 is
      Sign     : constant U32 := Interfaces.Shift_Left (U32 (X and 16#8000#), 16);
      Exponent : U32 := U32 (Interfaces.Shift_Right (X, 10) and 16#1F#);
      Fraction : U32 := U32 (X and 16#3FF#);
   begin
      if Exponent = 16#1F# then
         Exponent := 16#FF#;
      elsif Exponent /= 0 then
         Exponent := Exponent + 112;
      elsif Fraction /= 0 then
         --  subnormal: move the first 1 of the fraction to the place of the implicit one
         Exponent := 113;
         for I in 1 .. 10 loop
            exit when (Fraction and 16#400#) /= 0;
            Fraction := Interfaces.Shift_Left (Fraction, 1);
            Exponent := Exponent - 1;
         end loop;
         Fraction := Fraction and 16#3FF#;
      end if;
      return F32_From_Bits (Sign or Interfaces.Shift_Left (Exponent, 23) or Interfaces.Shift_Left (Fraction, 13));
   end F16_From_Bits;

   function F16_To_Bits (X : F64) return U16 is
      Bits  : constant U64 := F64_To_Bits (X);
      Sign  : constant U64 := Interfaces.Shift_Right (Bits, 48) and 16#8000#;
      Rest  : U64 := Bits and 16#7FFF_FFFF_FFFF_FFFF#;
      Shift : Natural := 42;
      Odd   : U64;
   begin
      if Rest > 16#7FF0_0000_0000_0000# then
         Odd := Interfaces.Shift_Right (Rest, 42) and 16#3FF#;
         return U16'Mod (Sign or 16#7C00# or (if Odd = 0 then 16#200# else Odd));
      elsif Rest >= 16#40EF_FE00_0000_0000# then
         return U16'Mod (Sign or 16#7C00#);
      elsif Rest <= 16#3E60_0000_0000_0000# then
         return U16'Mod (Sign);
      elsif Rest >= 16#3F10_0000_0000_0000# then
         Rest := Rest - 16#3F00_0000_0000_0000#;
      else
         Shift := 1051 - Natural (Interfaces.Shift_Right (Rest, 52));
         Rest := (Rest and 16#F_FFFF_FFFF_FFFF#) or 16#10_0000_0000_0000#;
      end if;
      Odd := Interfaces.Shift_Right (Rest, Shift) and 1;
      return U16'Mod (Sign or Interfaces.Shift_Right (Rest + (Interfaces.Shift_Left (U64 (1), Shift - 1) - 1 + Odd), Shift));
   end F16_To_Bits;

   function F16_To_Bits (X : F32) return U16 is
      Bits : constant U32 := F32_To_Bits (X);
      Rest : constant U32 := Interfaces.Shift_Right (Bits, 13) and 16#3FF#;
   begin
      if (Bits and 16#7FFF_FFFF#) <= 16#7F80_0000# then
         return F16_To_Bits (F64 (X));
      end if;
      return U16'Mod ((Interfaces.Shift_Right (Bits, 16) and 16#8000#) or 16#7C00# or (if Rest = 0 then 16#200# else Rest));
   end F16_To_Bits;

   --  Input has fewer bytes left than Needed
   function Input_Ends (Input : Cursor; Needed : U64) return Status
   is ((Ok      => False,
        Kind    => (if Input.Fixed then Invalid else Short_Input),
        Path    => null,
        Message => End_Of_Input'Access,
        Needed  => Needed,
        Left    => Remaining (Input),
        Offset  => U64 (Input.Pos)))
   with Pre => Input.Pos <= Input.Limit;

   --  Input has Missing bytes too few, or more
   function Input_Lacks (Input : Cursor; Missing : U64) return Status
   is (Input_Ends (Input, (if Missing > U64'Last - Remaining (Input) then U64'Last else Remaining (Input) + Missing)));

   --  Output cannot have as many bytes more as Needed
   function Output_Full (Output : Byte_Vector; Needed : U64) return Status
   is ((Ok      => False,
        Kind    => Short_Output,
        Path    => null,
        Message => Too_Long'Access,
        Needed  => Needed,
        Left    => Max_Length - Byte_Vectors.Length (Output),
        Offset  => Byte_Vectors.Length (Output)));

   function Image (St : Status) return String
   with SPARK_Mode => Off
   is
      function Number (N : U64) return String is
         S : constant String := N'Image;
      begin
         return S (S'First + 1 .. S'Last);
      end Number;

      Where : constant String := (if St.Path = null then "" else St.Path.all & ": ");
      What  : constant String := (if St.Message = null then "failed" else St.Message.all);
   begin
      if St.Ok then
         return "ok";
      elsif St.Needed = 0 then
         return Where & What;
      end if;
      return Where & What & ": " & Number (St.Needed) & (if St.Needed = 1 then " byte" else " bytes")
        & " needed at offset " & Number (St.Offset) & ", " & Number (St.Left) & " left";
   end Image;

   function Fits (Data : Bytes; Input : Cursor; Size : U64) return Boolean
   is (Input.Pos < Input.Limit
       and then Input.Pos >= Data'First
       and then Input.Limit - 1 <= Data'Last
       and then Size <= U64 (Input.Limit - Input.Pos));

   --  The Size bytes at Input.Pos as an unsigned integer
   procedure Read_Bits (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U64; St : out Status)
   with
     Pre  => Valid (Data, Input) and then Size <= 8,
     Post =>
       Valid (Data, Input)
       and then Input.Limit = Input.Limit'Old
       and then Input.Pos = Input.Pos'Old + (if St.Ok then Size else 0)
   is
   begin
      V := 0;
      if not Fits (Data, Input, U64 (Size)) then
         St := Input_Ends (Input, U64 (Size));
         return;
      end if;
      for I in 0 .. Size - 1 loop
         V := Interfaces.Shift_Left (V, 8) or U64 (Data (Input.Pos + (if Little then Size - 1 - I else I)));
      end loop;
      Input.Pos := Input.Pos + Size;
      St := Success;
   end Read_Bits;

   procedure Write_Bits (Output : in out Byte_Vector; V : U64; Size : Positive; Little : Boolean; St : out Status)
   with Pre => Size <= 8
   is
      Data : Bytes (0 .. Size - 1) := [others => 0];
   begin
      if Byte_Vectors.Length (Output) > Max_Length - U64 (Size) then
         St := Output_Full (Output, U64 (Size));
         return;
      end if;
      for I in 0 .. Size - 1 loop
         Data (if Little then I else Size - 1 - I) := U8'Mod (Interfaces.Shift_Right (V, I * 8));
      end loop;
      Byte_Vectors.Append (Output, Data);
      St := Success;
   end Write_Bits;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U8; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := U8'Mod (Bits);
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U16; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := U16'Mod (Bits);
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U32; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := U32'Mod (Bits);
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out U64; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := Bits;
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I8; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := I8 (To_I64 (Interfaces.Shift_Right_Arithmetic (Interfaces.Shift_Left (Bits, 64 - Size * 8), 64 - Size * 8)));
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I16; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := I16 (To_I64 (Interfaces.Shift_Right_Arithmetic (Interfaces.Shift_Left (Bits, 64 - Size * 8), 64 - Size * 8)));
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I32; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := I32 (To_I64 (Interfaces.Shift_Right_Arithmetic (Interfaces.Shift_Left (Bits, 64 - Size * 8), 64 - Size * 8)));
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out I64; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := To_I64 (Interfaces.Shift_Right_Arithmetic (Interfaces.Shift_Left (Bits, 64 - Size * 8), 64 - Size * 8));
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out F32; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := (if Size = 2 then F16_From_Bits (U16'Mod (Bits)) else F32_From_Bits (U32'Mod (Bits)));
   end Read;

   procedure Read
     (Data : Bytes; Input : in out Cursor; Size : Positive; Little : Boolean; V : out F64; St : out Status)
   is
      Bits : U64;
   begin
      Read_Bits (Data, Input, Size, Little, Bits, St);
      V := F64_From_Bits (Bits);
   end Read;

   procedure Write (Output : in out Byte_Vector; V : U8; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64 (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : U16; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64 (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : U32; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64 (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : U64; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, V, Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : I8; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64'Mod (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : I16; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64'Mod (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : I32; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64'Mod (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : I64; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, U64'Mod (V), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : F32; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, (if Size = 2 then U64 (F16_To_Bits (V)) else U64 (F32_To_Bits (V))), Size, Little, St);
   end Write;

   procedure Write (Output : in out Byte_Vector; V : F64; Size : Positive; Little : Boolean; St : out Status)
   is
   begin
      Write_Bits (Output, F64_To_Bits (V), Size, Little, St);
   end Write;

   procedure Read_Bytes (Data : Bytes; Input : in out Cursor; Length : U64; V : out Byte_Vector; St : out Status) is
   begin
      if Length = 0 then
         V := Byte_Vectors.To_Vector ([1 .. 0 => 0]);
         St := Success;
      elsif not Fits (Data, Input, Length) then
         V := Byte_Vectors.To_Vector ([1 .. 0 => 0]);
         St := Input_Ends (Input, Length);
      else
         V := Byte_Vectors.To_Vector (Data (Input.Pos .. Input.Pos + (Natural (Length) - 1)));
         Input.Pos := Input.Pos + Natural (Length);
         St := Success;
      end if;
   end Read_Bytes;

   procedure Read_Bytes (Data : Bytes; Input : in out Cursor; V : out Bytes; St : out Status) is
   begin
      if V'Length = 0 then
         V := [others => 0];
         St := Success;
      elsif not Fits (Data, Input, U64 (V'Length)) then
         V := [others => 0];
         St := Input_Ends (Input, U64 (V'Length));
      else
         V := Data (Input.Pos .. Input.Pos + (V'Length - 1));
         Input.Pos := Input.Pos + V'Length;
         St := Success;
      end if;
   end Read_Bytes;

   procedure Write_Bytes (Output : in out Byte_Vector; V : Bytes; St : out Status) is
   begin
      if U64 (V'Length) > Max_Length - Byte_Vectors.Length (Output) then
         St := Output_Full (Output, U64 (V'Length));
         return;
      end if;
      Byte_Vectors.Append (Output, V);
      St := Success;
   end Write_Bytes;

   procedure Write_Bytes (Output : in out Byte_Vector; V : Byte_Vector; Length : U64; St : out Status) is
   begin
      if Byte_Vectors.Length (V) < Length then
         St := (Ok => False, Kind => Bad_Value, Message => Too_Few_Bytes'Access, others => <>);
      elsif Length > Max_Length - Byte_Vectors.Length (Output) then
         St := Output_Full (Output, Length);
      else
         if Length > 0 then
            declare
               Data : constant Bytes := Byte_Vectors.To_Bytes (V);
            begin
               Byte_Vectors.Append (Output, Data (0 .. Natural (Length) - 1));
            end;
         end if;
         St := Success;
      end if;
   end Write_Bytes;

   procedure Sub_Range (Input : in out Cursor; Length : U64; Sub : out Cursor; St : out Status) is
   begin
      if Length > U64 (Input.Limit - Input.Pos) then
         Sub := (Pos => Input.Pos, Limit => Input.Pos, Fixed => True);
         St := Input_Ends (Input, Length);
      else
         Sub := (Pos => Input.Pos, Limit => Input.Pos + Natural (Length), Fixed => True);
         Input.Pos := Sub.Limit;
         St := Success;
      end if;
   end Sub_Range;

   procedure Sub_Range_At (Whole : Cursor; Offset : U64; Sub : out Cursor; St : out Status) is
   begin
      if Offset > U64 (Whole.Limit - Whole.Pos) then
         Sub := (Pos => Whole.Limit, Limit => Whole.Limit, Fixed => Whole.Fixed);
         St := Input_Ends (Whole, Offset);
      else
         Sub := (Pos => Whole.Pos + Natural (Offset), Limit => Whole.Limit, Fixed => Whole.Fixed);
         St := Success;
      end if;
   end Sub_Range_At;

   procedure Sub_Range_At (Whole : Cursor; Offset, Length : U64; Sub : out Cursor; St : out Status) is
      Rest : Cursor;
   begin
      Sub_Range_At (Whole, Offset, Rest, St);
      Sub := (Pos => Rest.Pos, Limit => Rest.Pos, Fixed => True);
      if St.Ok then
         if Length > U64 (Rest.Limit - Rest.Pos) then
            St := Input_Ends (Rest, Length);
         else
            Sub.Limit := Rest.Pos + Natural (Length);
         end if;
      end if;
   end Sub_Range_At;

   function Little_Endian return Boolean
   is (System."=" (System.Default_Bit_Order, System.Low_Order_First));

end Bgn;
)BGN";
}  // namespace ebm2ada
