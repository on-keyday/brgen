with Ada.Strings.Fixed;
with Ada.Strings.Unbounded;
with Ada.Text_IO;

package body Cross is
   use Ada.Strings.Unbounded;
   use type Bgn.U8, Bgn.U64, Bgn.F64;

   Hex : constant String := "0123456789abcdef";

   Value  : Unbounded_String;  --  the members n and v
   Result : Unbounded_String;  --  the others
   First  : Boolean := True;   --  no comma before the next one
   Whole  : Boolean := False;  --  the value is complete

   function Number (N : Natural) return String
   is (Ada.Strings.Fixed.Trim (N'Image, Ada.Strings.Both));

   function Quoted (S : String) return String is
      R : Unbounded_String;
   begin
      for C of S loop
         if C in '"' | '\' then
            Append (R, '\' & C);
         elsif Character'Pos (C) in 16#20# .. 16#7E# then
            Append (R, C);
         else
            Append (R, "\u00" & Hex (Character'Pos (C) / 16 + 1) & Hex (Character'Pos (C) mod 16 + 1));
         end if;
      end loop;
      return '"' & To_String (R) & '"';
   end Quoted;

   procedure Separate_It is
   begin
      if not First then
         Append (Value, ',');
      end if;
      First := False;
   end Separate_It;

   procedure Start is
   begin
      Value := Null_Unbounded_String;
      Result := Null_Unbounded_String;
      First := True;
      Whole := False;
   end Start;

   procedure Open (C : Character) is
   begin
      Separate_It;
      Append (Value, C);
      First := True;
   end Open;

   procedure Close (C : Character) is
   begin
      Append (Value, C);
      First := False;
   end Close;

   procedure Key (Name : String) is
   begin
      Separate_It;
      Append (Value, Quoted (Name) & ':');
      First := True;
   end Key;

   procedure Text (S : String) is
   begin
      Separate_It;
      Append (Value, Ada.Strings.Fixed.Trim (S, Ada.Strings.Both));
   end Text;

   procedure Quote (S : String) is
   begin
      Text (Quoted (S));
   end Quote;

   procedure Real (V : Bgn.F64) is
      Bits : Bgn.U64 := Bgn.F64_To_Bits (V);
      S    : String (1 .. 16);
   begin
      if V /= V then
         Quote ("f:nan");
         return;
      end if;
      for C of reverse S loop
         C := Hex (Natural (Bits and 15) + 1);
         Bits := Bgn.Shift_Right (Bits, 4);
      end loop;
      Quote ("f:" & S);
   end Real;

   procedure Flag (V : Boolean) is
   begin
      Text (if V then "1" else "0");
   end Flag;

   procedure Decoded (Consumed : Natural) is
   begin
      Append (Value, """n"":" & Number (Consumed) & ",""v"":");
      First := True;
   end Decoded;

   procedure End_Of_Value is
   begin
      Append (Value, ',');
      Whole := True;
   end End_Of_Value;

   procedure Encoded (Output : Bgn.Bytes) is
      S : String (1 .. Output'Length * 2);
      I : Natural := 0;
   begin
      for B of Output loop
         S (I + 1) := Hex (Natural (B / 16) + 1);
         S (I + 2) := Hex (Natural (B mod 16) + 1);
         I := I + 2;
      end loop;
      Append (Result, """s"":""ok"",""o"":""" & S & """,");
   end Encoded;

   procedure Finish (Phase, Error : String; Crash : Boolean) is
   begin
      Append (Result, """s"":" & Quoted (Phase) & ",""e"":" & Quoted (Error) & ",""c"":" & (if Crash then "true" else "false") & ",");
   end Finish;

   procedure Print (Index : Natural) is
   begin
      Ada.Text_IO.Put_Line ("{" & (if Whole then To_String (Value) else "") & To_String (Result) & """i"":" & Number (Index) & "}");
      Ada.Text_IO.Flush;
   end Print;
end Cross;
