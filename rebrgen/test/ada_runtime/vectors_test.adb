with Ada.Command_Line;
with Ada.Text_IO;
with Bgn;
with Memory;

--  The bodies of the vectors of the runtime are outside of SPARK: what their contracts say is tried here
procedure Vectors_Test is
   use type Bgn.U8, Bgn.U32, Bgn.U64, Bgn.Bytes, Bgn.Byte_Vector;

   type Row is record
      Id   : Bgn.U32 := 0;
      Data : Bgn.Byte_Vector;
   end record;

   package Numbers is new Bgn.Vectors (Bgn.U32);
   package Rows is new Bgn.Object_Vectors (Row);

   type Table is record
      Items : Rows.Vector;
      Sizes : Numbers.Vector;
   end record;

   package Tables is new Bgn.Object_Vectors (Table);
   use type Rows.Vector, Numbers.Vector, Tables.Vector;

   Failed : Boolean := False;

   procedure Check (What : String; Ok : Boolean) is
   begin
      if not Ok then
         Failed := True;
         Ada.Text_IO.Put_Line ("FAIL " & What);
      end if;
   end Check;

   function New_Row (Id : Bgn.U32; Length : Natural) return Row
   is (Id => Id, Data => Bgn.Byte_Vectors.To_Vector ([1 .. Length => Bgn.U8'Mod (Id)]));

   function New_Table (Count : Natural) return Table is
   begin
      return T : Table do
         for I in 1 .. Count loop
            Rows.Append (T.Items, New_Row (Bgn.U32 (I), I));
            Numbers.Append (T.Sizes, Bgn.U32 (I));
         end loop;
      end return;
   end New_Table;

   procedure Empty_Ones is
      A, B   : Bgn.Byte_Vector;
      R      : Rows.Vector := Rows.Empty;
      N      : Numbers.Vector;
      Before : constant Natural := Memory.Total;
   begin
      B := A;
      Bgn.Byte_Vectors.Clear (B);
      Rows.Clear (R);
      Numbers.Clear (N);
      Bgn.Byte_Vectors.Append (A, [1 .. 0 => 0]);
      Check ("empty: equal", A = B and then R = Rows.Empty and then N = Numbers.Empty);
      Check ("empty: length", Bgn.Byte_Vectors.Length (A) = 0 and then Rows.Length (R) = 0);
      Check ("empty: To_Bytes", Bgn.Byte_Vectors.To_Bytes (A)'Length = 0 and then Bgn.Byte_Vectors.To_Bytes (A)'First = 0);
      Check ("empty: no memory", Memory.Total = Before);
   end Empty_Ones;

   procedure Copies is
      A : Table := New_Table (9);
      B : Table := A;
      C : Tables.Vector;
   begin
      Check ("copy: equal", A = B);
      Rows.Replace (B.Items, 3, New_Row (99, 2));
      Numbers.Replace (B.Sizes, 0, 77);
      Check ("copy: the first one stays", A = New_Table (9) and then A /= B);
      Rows.Ref (B.Items, 0).Data := Rows.Element (A.Items, 8).Data;
      Check ("copy: a part", Bgn.Byte_Vectors.Length (Rows.Element (B.Items, 0).Data) = 9 and then A = New_Table (9));
      A := A;
      Check ("copy: to itself", A = New_Table (9));
      --  a part of the vector as the new value of all of it, and as a new element
      Rows.Append (A.Items, Rows.Element (A.Items, 0));
      Check ("copy: an own element", Rows.Element (A.Items, 9) = New_Row (1, 1));
      Tables.Append (C, A);
      Tables.Append (C, Tables.Element (C, 0));
      Check ("copy: two levels", Tables.Element (C, 0) = Tables.Element (C, 1));
      Rows.Clear (A.Items);
      Check ("copy: after a clear", Rows.Length (A.Items) = 0 and then Rows.Length (Tables.Element (C, 0).Items) = 10);
   end Copies;

   procedure Longest is
      --  as long as an array can be, and never read: there is no such memory
      pragma Warnings (Off, "*overlays smaller object*");
      pragma Warnings (Off, "*may be erroneous*");
      pragma Warnings (Off, "*size of*");
      Place : aliased Bgn.U8 := 0;
      Huge  : Bgn.Bytes (0 .. Natural'Last - 1)
      with Import, Address => Place'Address;
      V     : Bgn.Byte_Vector := Bgn.Byte_Vectors.To_Vector ([1, 2]);
   begin
      Bgn.Byte_Vectors.Append (V, Huge);
      Check ("too long: refused", False);
   exception
      when Constraint_Error =>
         Check ("too long: the vector stays", V = Bgn.Byte_Vectors.To_Vector ([1, 2]));
   end Longest;

   procedure Outside is
      V : constant Bgn.Byte_Vector := Bgn.Byte_Vectors.To_Vector ([1, 2]);
      X : Bgn.U8;
   begin
      X := Bgn.Byte_Vectors.Element (V, 2);
      Check ("index: refused" & X'Image, False);
   exception
      when Constraint_Error => null;
   end Outside;

   Raised : Natural := 0;

   --  Everything that takes memory, with the allocation At refused. True: nothing was refused.
   function Without_Memory (At_Allocation : Natural) return Boolean is
      Kept : constant Table := New_Table (5);
      Copy : Table := New_Table (2);
      More : Tables.Vector;
   begin
      Memory.Fail_At := At_Allocation;
      begin
         Tables.Append (More, Kept);
         Copy := Kept;
         Rows.Append (Copy.Items, New_Row (6, 6));
         Bgn.Byte_Vectors.Append (Rows.Ref (Copy.Items, 0).Data, [1 .. 50 => 7]);
         Numbers.Append (Copy.Sizes, 1);
         Tables.Append (More, Copy);
         Tables.Replace (More, 0, Copy);
      exception
         when Storage_Error | Program_Error =>
            Raised := Raised + 1;
      end;
      return All_Of_It : constant Boolean := Memory.Fail_At > 0 do
         Memory.Fail_At := 0;
         Check ("no memory: the source stays," & At_Allocation'Image, Kept = New_Table (5));
         --  every vector can still be used
         Copy := Kept;
         Tables.Append (More, Copy);
         Check ("no memory: used again," & At_Allocation'Image, Tables.Element (More, Tables.Length (More) - 1) = Kept);
      end return;
   end Without_Memory;

   type Test_Access is access procedure;

   procedure Balanced (What : String; Test : not null access procedure) is
      Before : Integer;
   begin
      Test.all;  --  what the runtime of Ada keeps for itself is there after this
      Before := Memory.Live;
      Test.all;
      Check (What & ": freed," & Integer'Image (Memory.Live - Before) & " left", Memory.Live = Before);
   end Balanced;

   Before      : Integer;
   Allocations : Natural := 0;
   Lost        : Integer := 0;
begin
   Balanced ("empty", Empty_Ones'Access);
   Balanced ("copies", Copies'Access);
   Balanced ("too long", Longest'Access);
   Balanced ("index", Outside'Access);

   for At_Allocation in 1 .. 10_000 loop
      Before := Memory.Live;
      exit when Without_Memory (At_Allocation);
      Allocations := At_Allocation;
      Lost := Lost + (Memory.Live - Before);
   end loop;
   Check ("no memory: an exception each time", Allocations > 20 and then Raised = Allocations);
   Check ("no memory: nothing is lost", Lost = 0);
   Check ("wrong free:" & Memory.Wrong'Image, Memory.Wrong = 0);
   Ada.Text_IO.Put_Line
     ("allocations refused:" & Allocations'Image & ", blocks lost in them:" & Lost'Image);

   --  the cost of a longer vector: the elements that are there are not copied again
   for Count in 1 .. 2 loop
      declare
         Length : constant Natural := (if Count = 1 then 500 else 5_000);
         V      : Rows.Vector;
         One    : constant Row := New_Row (1, 100);
         Start  : constant Natural := Memory.Total;
         Used   : Natural;
      begin
         for I in 1 .. Length loop
            Rows.Append (V, One);
         end loop;
         Used := Memory.Total - Start;
         Ada.Text_IO.Put_Line ("append" & Length'Image & " rows:" & Used'Image & " allocations");
         Check ("append: a fixed number of allocations", Used <= 2 * Length + 20);
      end;
   end loop;

   if Failed then
      Ada.Command_Line.Set_Exit_Status (1);
   else
      Ada.Text_IO.Put_Line ("ok");
   end if;
end Vectors_Test;
