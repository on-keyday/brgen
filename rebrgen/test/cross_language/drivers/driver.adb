--  Driver of the cross language test for ebm2ada. See ../README.md for the protocol.
--  run.py writes the package Formats from the declarations of the generated package: Run decodes
--  into an object of the format of the name, dumps its members with the procedures of Cross, and
--  encodes it. Ada has no reflection.
with Ada.Command_Line;
with Ada.Environment_Variables;
with Ada.Exceptions;
with Ada.IO_Exceptions;
with Ada.Strings.Fixed;
with Ada.Strings.Unbounded;
with Ada.Text_IO;
with Bgn;
with Cross;
with Formats;

procedure Main is
   use Ada.Strings.Unbounded;
   use type Bgn.U8;

   Cases : Ada.Text_IO.File_Type;
   Start : constant Natural := Natural'Value (Ada.Command_Line.Argument (2));
   Reuse : constant Boolean := Ada.Environment_Variables.Exists ("EBM_CROSS_REUSE");
   Index : Natural := 0;

   function Digit (C : Character) return Bgn.U8
   is (if C <= '9' then Character'Pos (C) - 48 else Character'Pos (C) - 87);

   procedure Run_Case (Line : String) is
      Tab   : constant Natural := Ada.Strings.Fixed.Index (Line, [1 => ASCII.HT]);
      Name  : constant String := (if Tab = 0 then Line else Line (Line'First .. Tab - 1));
      Hex   : constant String := (if Tab = 0 then "" else Line (Tab + 1 .. Line'Last));
      Data  : Bgn.Bytes (0 .. Hex'Length / 2 - 1);
      Phase : Unbounded_String := To_Unbounded_String ("decode");
   begin
      for I in Data'Range loop
         Data (I) := Digit (Hex (Hex'First + I * 2)) * 16 + Digit (Hex (Hex'First + I * 2 + 1));
      end loop;
      Cross.Start;
      begin
         Formats.Run (Name, Data, Reuse, Phase);
      exception
         when E : others =>
            --  a check of the generated code goes through St: an exception is a crash
            Cross.Finish (To_String (Phase), Ada.Exceptions.Exception_Name (E) & ": " & Ada.Exceptions.Exception_Message (E), True);
      end;
   end Run_Case;
begin
   Ada.Text_IO.Open (Cases, Ada.Text_IO.In_File, Ada.Command_Line.Argument (1));
   loop
      declare
         Line : constant String := Ada.Text_IO.Get_Line (Cases);
      begin
         if Index >= Start and then Line'Length > 0 then
            Run_Case (Line);
            Cross.Print (Index);
         end if;
         Index := Index + 1;
      end;
   end loop;
exception
   when Ada.IO_Exceptions.End_Error =>
      null;
end Main;
