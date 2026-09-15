@echo off

for %%f in (PRJ\*.prj) do tc /m %%f

cd ..
copy prj\*.exe
del prj\*.exe
del prj\*.dsk
del prj\*.sym
del *.obj