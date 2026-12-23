int stoi(char *str, char stop){
	int decimal = 0;
	while(*str != stop){
		decimal = decimal * 10 + *str - '0';	
		str++;
	}
	return decimal;
}
