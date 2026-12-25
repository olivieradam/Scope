![AROS Scope](Scope.png)
This is a Simple AROS Scope,

It has support for AHI input in a Zune GUI. You can change gain, trigger, time base and the vertical position or pause the acquisition using the control panel. You can also load sound datatypes (8SVX, WAVE) and play them through the scope.

It tries not to make an exclusive use of AHI.

As a bonus, on real metal, it should de able to swap the AHI MIC input for the **mixer output** with the help of the *Prefs/AHI* mixer input mode, meaning you may connect the output of sound applications to the scope input!

![AROS Scope running](Scope_running.png)

It is tested on AROS x86_64 SMP, in a VirtualBox environment (Intel HDAudio adapter).

The metamake file is using The AROS Build System, so copy/clone the files in a dir under AROS/contrib sources to compile it. 

- Build the icon with: make contrib-sci-scope-icon

- Build the binary with: make contrib-sci-scope

Files will be created under Extras/Multimedia/Scope
