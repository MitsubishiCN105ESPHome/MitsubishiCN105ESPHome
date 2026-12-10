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

bool CN105Climate::setFunctions(heatpumpFunctions const& functions) {
    if (!this->profile_->allow_operation(cn105::ProfileFeature::AUXILIARY_CONTROLS)) {
        return false;
    }

    this->functions_edits_.begin_write();
    prepareSetPacket(this->functions_first_packet_, PACKET_LEN);
    prepareSetPacket(this->functions_second_packet_, PACKET_LEN);
    if (!this->profile_->encode_functions(this->functions_first_packet_, this->functions_second_packet_, functions)) {
        return false;
    }

    this->functions_write_in_flight_ = true;   // from here every end of the attempt is counted once
    this->functions_first_packet_[21] = checkSum(this->functions_first_packet_, 21);
    this->functions_second_packet_[21] = checkSum(this->functions_second_packet_, 21);

    // Sequence, each step sent once the previous one is answered:
    //   settings read (0x02, saves the power) -> part 1 -> part 2 -> power-on write (restores it)
    // With restore_state_after_functions off nothing is saved or restored: the sequence is part 1 -> part 2.
    this->functions_snapshot_.discard();
    if (this->functions_snapshot_.enabled()) {
        this->sendFunctionsSettingsSavePower();
    } else {
        this->sendFirstFunctionsPacket();
    }

    return true;
}
