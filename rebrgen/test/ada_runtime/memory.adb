package body Memory is
   use type System.Address;

   function Real_Malloc (Size : Interfaces.C.size_t) return System.Address
   with Import, Convention => C, External_Name => "__real_malloc";

   procedure Real_Free (Item : System.Address)
   with Import, Convention => C, External_Name => "__real_free";

   Places : array (1 .. 100_000) of System.Address := [others => System.Null_Address];
   Last   : Natural := 0;

   function Malloc (Size : Interfaces.C.size_t) return System.Address is
      Item : System.Address;
   begin
      if Fail_At > 0 then
         Fail_At := Fail_At - 1;
         if Fail_At = 0 then
            return System.Null_Address;
         end if;
      end if;
      Item := Real_Malloc (Size);
      Total := Total + 1;
      Live := Live + 1;
      for Place of Places (1 .. Last) loop
         if Place = System.Null_Address then
            Place := Item;
            return Item;
         end if;
      end loop;
      Last := Last + 1;
      Places (Last) := Item;
      return Item;
   end Malloc;

   procedure Free (Item : System.Address) is
   begin
      if Item = System.Null_Address then
         return;
      end if;
      for Place of reverse Places (1 .. Last) loop
         if Place = Item then
            Place := System.Null_Address;
            Live := Live - 1;
            Real_Free (Item);
            return;
         end if;
      end loop;
      Wrong := Wrong + 1;
   end Free;
end Memory;
