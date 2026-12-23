![AROS Scope](Scope.png)
This is a Simple AROS Scope,

For now it has support for AHI input (MIC for instance) in a Zune GUI. You can change gain, trigger, time and the vertical position or pause the acquisition using knobs:

![AROS Scope running](Scope_runnning.png)

It is tested on AROS x86_64 v1 SMP, in a VirtualBox environment (Intel AudioHD adapter).

The metamake file is using The AROS Build System, so copy/clone the files in a dir under AROS/contrib sources to compile it. 

Build the icon with: make contrib-sci-scope-icon

Build the binary with: make contrib-sci-scope

Files will be created under Extras/Multimedia/Scope
