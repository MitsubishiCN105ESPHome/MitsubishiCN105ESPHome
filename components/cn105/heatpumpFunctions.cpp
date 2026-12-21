#include "cn105.h"
#include "heatpumpFunctions.h"
#include "Globals.h"

using namespace esphome;
//#region heatpump_functions fonctions clim

void CN105Climate::functionsArrived() {
    if (this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
        this->profile_->apply_functions();
    }
}

bool CN105Climate::setFunctions() {
    if (!this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
        return false;
    }

    // Sequence, each step sent once the previous one is answered (and claiming the bus in that same call,
    // so nothing else can write in between):
    //   1. settings read (0x02): snapshot the power
    //   2. read the unit's table (0x20 -> 0x22) into the in-memory copy
    //   3. put ONLY the codes the user changed on top of it, write it (0x1F -> 0x21)
    //   4. read the table back (0x20 -> 0x22)
    //   5. power-on write (restores the power)
    // The packets are encoded at step 3, from the table step 2 just refreshed.
    // With restore_state_after_functions off nothing is saved or restored: the sequence is steps 2 to 4.
    this->functions_edits_.begin_write();
    this->functions_write_in_flight_ = true;   // from here every end of the attempt is counted once
    this->functions_write_part_failed_ = false;
    this->functions_write_stage_ = FunctionsWriteStage::READ_BEFORE;
    // The PAC cache's function settings replies are stale from here on. Step 2's replies refill them with
    // the values from before the write, so writeFunctionsTable() drops them again right before step 3 sends;
    // step 4's replies refill them with what the unit holds after the write.
    this->invalidatePacCacheEntry(FUNCTIONS_GET_PART1);
    this->invalidatePacCacheEntry(FUNCTIONS_GET_PART2);

    this->functions_snapshot_.discard();
    if (this->functions_snapshot_.enabled()) {
        this->sendFunctionsSettingsSavePower();
    } else {
        this->sendFunctionsReadPart1();
    }

    return true;
}
