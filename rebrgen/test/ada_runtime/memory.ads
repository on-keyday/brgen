--  Stands between the program and malloc / free (the linker option --wrap): counts what is there,
--  finds a wrong free, and lets an allocation fail
with Interfaces.C;
with System;

package Memory is
   Live   : Integer := 0;  --  allocations that are not freed
   Total  : Natural := 0;  --  all of them
   Wrong  : Natural := 0;  --  a free of something that is not there
   Fail_At : Natural := 0;  --  the allocation, from now, that gives no memory; 0: none

   function Malloc (Size : Interfaces.C.size_t) return System.Address
   with Export, Convention => C, External_Name => "__wrap_malloc";

   procedure Free (Item : System.Address)
   with Export, Convention => C, External_Name => "__wrap_free";
end Memory;
