# To set up the build environment

sudo apt install libxrandr-dev
sudo apt install libxinerama-dev 
sudo apt install libxinerama-dev 
sudo apt install libxcursor-dev
sudo apt install libxi-dev
sudo apt install libsdl2-dev

Download at least Yosys 0.70 build via instructions at
https://yosyshq.net/yosys/download.html and extract and source the
environment script. I put mine in the default $HOME/oss-cad-suite
directory.

# To build

source ~/oss-cad-suite/environment
source .venv/bin/activate

cmake -B build
cmake --build build/app
cmake --build build/twin
cmake --build build/fw
cmake --build build/CPLD


# To flash firmware

The .venv supplies `west` build tools. You can just do

        `west flash`

to flash the firmware onto the NexRx board -- assuming you have
attached a SWD debugger to one of the SWD connectors. I use the
genuine ST Micro STLink V2, which you can buy for a dozen dollars. But
JLink (hate their license requirements) or cheap knockoff STLinks or
CMSIS SWD debugger dongles will all work.
