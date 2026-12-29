--  The JSON of one case of the cross language test (driver.adb)
with Bgn;

package Cross is
   procedure Start;
   --  The parts of a value
   procedure Open (C : Character);
   procedure Close (C : Character);
   procedure Key (Name : String);
   procedure Text (S : String);    --  as it is
   procedure Quote (S : String);   --  a string of JSON
   procedure Real (V : Bgn.F64);
   procedure Flag (V : Boolean);

   --  Between them, the value is written
   procedure Decoded (Consumed : Natural);
   procedure End_Of_Value;

   procedure Encoded (Output : Bgn.Bytes);
   --  Phase is where it failed
   procedure Finish (Phase, Error : String; Crash : Boolean);
   procedure Print (Index : Natural);
end Cross;
