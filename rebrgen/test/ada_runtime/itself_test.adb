with Ada.Command_Line;
with Ada.Exceptions;
with Ada.Text_IO;
with Bgn;
with Itself;
with Memory;

--  The assignments of itself.bgn: the value that comes out, and that everything is freed once
procedure Itself_Test is
   use type Bgn.Bytes;

   Tree  : constant Bgn.Bytes := [1, 1, 2, 1, 3, 0];  --  1 > 2 > 3
   Failed : Boolean := False;

   procedure Check (What : String; Ok : Boolean) is
   begin
      if not Ok then
         Failed := True;
         Ada.Text_IO.Put_Line ("FAIL " & What);
      end if;
   end Check;

   generic
      Name : String;
      type Format is private;
      with procedure Decode (Self : in out Format; Data : Bgn.Bytes; Input : in out Bgn.Cursor; St : out Bgn.Status);
   procedure Run (Value : Bgn.Bytes; Result : Bgn.U8);

   --  the format compares the last byte with what its function gives
   procedure Run (Value : Bgn.Bytes; Result : Bgn.U8) is
      procedure Once is
         Data  : constant Bgn.Bytes := Value & [0 => Result];
         Input : Bgn.Cursor := Bgn.Start (Data);
         Self  : Format;
         St    : Bgn.Status;
      begin
         Decode (Self, Data, Input, St);
         Check (Name & ": " & Bgn.Image (St), St.Ok);
      end Once;
      Before : Integer;
   begin
      Once;
      Before := Memory.Live;
      Once;
      Check (Name & ": freed," & Integer'Image (Memory.Live - Before) & " left", Memory.Live = Before);
   exception
      when E : others =>
         Check (Name & ": " & Ada.Exceptions.Exception_Message (E), False);
   end Run;

   --  a .bgn has no assignment to a field of one value in a branch: Set by itself
   procedure Set_To_Whole is
      use type Bgn.U64;
      package Trees renames Itself.Tree_Vectors;
      T : Itself.Tree;
   begin
      Trees.Append (T.Children, (V => 2, others => <>));
      Trees.Set (T.Children, T);
      Check ("Set: the copy has the old child", Trees.Length (T.Children) = 1 and then Trees.Length (Trees.Element (T.Children, 0).Children) = 1);
      Trees.Set (T.Children, Trees.Element (Trees.Element (T.Children, 0).Children, 0));
      Check ("Set: a part of it", Trees.Length (Trees.Element (T.Children, 0).Children) = 0);
   end Set_To_Whole;

   Before : Integer;

   procedure Run_ChildrenIntoAChild is new Run ("ChildrenIntoAChild", Itself.ChildrenIntoAChild, Itself.Decode);
   procedure Run_ChildIntoWhole is new Run ("ChildIntoWhole", Itself.ChildIntoWhole, Itself.Decode);
   procedure Run_GrandchildrenIntoChildren is new Run ("GrandchildrenIntoChildren", Itself.GrandchildrenIntoChildren, Itself.Decode);
   procedure Run_WholeIntoAChild is new Run ("WholeIntoAChild", Itself.WholeIntoAChild, Itself.Decode);
   procedure Run_WholeAsNewChild is new Run ("WholeAsNewChild", Itself.WholeAsNewChild, Itself.Decode);
begin
   Run_ChildrenIntoAChild (Tree, 11);
   Run_ChildIntoWhole (Tree, 2);
   Run_GrandchildrenIntoChildren (Tree, 3);
   Run_WholeIntoAChild (Tree, 3);
   Run_WholeAsNewChild (Tree, 4);
   Set_To_Whole;
   Before := Memory.Live;
   Set_To_Whole;
   Check ("Set: freed", Memory.Live = Before);
   Check ("wrong free:" & Memory.Wrong'Image, Memory.Wrong = 0);
   if Failed then
      Ada.Command_Line.Set_Exit_Status (1);
   else
      Ada.Text_IO.Put_Line ("a value and a part of it: ok");
   end if;
end Itself_Test;
